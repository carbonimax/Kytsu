#include "kernel/memory.h"
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#endif
#if defined(KYTY_FEX_GUEST)
#include "libs/guestFiber.h"
#endif

#include "common/assert.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/singleton.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/gpuWaitProbe.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/guestStacks.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/memTrackProf.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <array>
#include <utility>
#include <atomic>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <cstdlib>
#include <cstring>
#include <magic_enum.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <dlfcn.h>
#if defined(__APPLE__) && (defined(__aarch64__) || defined(KYTY_RENDERER_REPLAY))
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#endif

namespace Libs::LibKernel::Memory {

namespace VirtualMemory = Common::VirtualMemory;

LIB_NAME("libkernel", "libkernel");

constexpr int PROT_CPU_READ  = 0x01;
constexpr int PROT_CPU_WRITE = 0x02;
constexpr int PROT_CPU_EXEC  = 0x04;
constexpr int PROT_GPU_READ  = 0x10;
constexpr int PROT_GPU_WRITE = 0x20;

constexpr uint64_t PAGE_TABLE_GRANULARITY       = 2ull * 1024ull * 1024ull;
constexpr uint64_t PAGE_DIRECTORY_GRANULARITY   = 1024ull * 1024ull * 1024ull;
constexpr uint64_t DEFAULT_FLEXIBLE_MEMORY_SIZE = 448ull * 1024ull * 1024ull;
// A game gets 12.5 GiB. A fixed 64 MiB cache and mapping table memory past the 64 MiB included
// for each of the CPU, GPU and AMM tables come off the top; flexible and direct memory share what
// is left. One 4 KiB table maps 2 MiB.
constexpr uint64_t GUEST_MEMORY_BUDGET   = 12800ull * 1024ull * 1024ull;
constexpr uint64_t RESERVED_CACHE_SIZE   = 64ull * 1024ull * 1024ull;
constexpr uint64_t INCLUDED_TABLE_MEMORY = 64ull * 1024ull * 1024ull;
constexpr uint64_t MAPPING_TABLE_SIZE    = 4ull * 1024ull;

static uint64_t                 g_guest_memory_size    = GUEST_MEMORY_BUDGET - RESERVED_CACHE_SIZE;
static uint64_t                 g_flexible_memory_size = DEFAULT_FLEXIBLE_MEMORY_SIZE;
static uint64_t                 g_cpu_table_memory     = INCLUDED_TABLE_MEMORY;
static uint64_t                 g_gpu_table_memory     = INCLUDED_TABLE_MEMORY;
static std::mutex g_program_gpu_domain;
static Graphics::RenderContext* g_gpu_resources        = nullptr;
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
static void (*g_test_gpu_range)(bool, uint64_t, size_t) = nullptr;
#endif

#if defined(KYTY_FEX_TEST_HOOKS)
static std::atomic<uint64_t> g_direct_pm4_mutation_calls {0};
uint64_t DirectPm4MutationCallsForTest() { return g_direct_pm4_mutation_calls.load(); }
#endif

static Graphics::RenderContext& GetGpuResources() {
	EXIT_IF(g_gpu_resources == nullptr);
	return *g_gpu_resources;
}

static bool IsGpuAddressRange(uint64_t vaddr, uint64_t size) {
	return Graphics::GuestRange {vaddr, size}.Valid();
}

// Advanced before a GPU unmap, which runs before the edit counts advance (SingleViewCounts).
static std::atomic<uint64_t> g_gpu_unmaps {0};
// KernelBatchMap2: the reserved targets of its fixed maps, unmapped from the GPU in one pass before
// its entries run (the batch holds g_memory_operation_mutex; null outside a batch).
static thread_local Graphics::RangeSet* g_batch_gpu_unmapped = nullptr;
static thread_local uint64_t            g_batch_gpu_skipped  = 0;

// KYTY_BATCH_UNMAP=0: no batched pass, every entry unmaps its own target (default on).
static bool BatchUnmapEnabled() {
	// FEX build: each unmap keeps its own command and origin (runtime unmaps served inline by a waiting CP
	// loop) and advances the single-view edit count; the batched pass does neither.
	if constexpr (Common::GuestMemory::FexBuild) return false;
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_BATCH_UNMAP");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

static void MapGpuRange(uint64_t vaddr, uint64_t size) {
#if defined(KYTY_FEX_TEST_HOOKS)
	g_direct_pm4_mutation_calls.fetch_add(1);
#endif
	if (g_batch_gpu_unmapped != nullptr) {
		// A later fixed map over this range replaces a mapping: it unmaps it from the GPU itself.
		g_batch_gpu_unmapped->Subtract(vaddr, size);
	}
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
	if (g_test_gpu_range != nullptr) g_test_gpu_range(true, vaddr, size);
#endif
	if (g_gpu_resources == nullptr || !IsGpuAddressRange(vaddr, size)) {
		return;
	}
	GetGpuResources().MapMemory(vaddr, size);
}

// reserved_target: the caller turned [vaddr, size) into a plain reservation first (fixed map).
static void UnmapGpuRange(uint64_t vaddr,uint64_t size,CommandOriginGuest origin=CommandOriginGuest::UnmapMemory,bool reserved_target=false) {
	if (reserved_target && g_batch_gpu_unmapped != nullptr && g_batch_gpu_unmapped->Contains(vaddr, size)) {
		g_batch_gpu_skipped++;
		return;
	}
	g_gpu_unmaps.fetch_add(1);
#if defined(KYTY_FEX_TEST_HOOKS)
	g_direct_pm4_mutation_calls.fetch_add(1);
#endif
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
	if (g_test_gpu_range != nullptr) g_test_gpu_range(false, vaddr, size);
#endif
	if (g_gpu_resources == nullptr || !IsGpuAddressRange(vaddr, size)) {
		return;
	}
	GetGpuResources().UnmapMemory(vaddr,size,origin);
}

// The caller holds E shared (HLE dispatch) and g_memory_operation_mutex while the GPU thread runs this unmap. On a range that
// is free or reserved under this lock the GPU caches nothing, so a CP retry loop may serve it inline (ProcessOneRuntimeUnmap)
// instead of waiting for E behind this caller. A committed range being replaced keeps UnmapMemory.
static CommandOriginGuest FreshGpuUnmapOrigin() {
	return Common::GuestMemory::FexDomain() && !Graphics::GuestGpu::IsGpuThread() ? CommandOriginGuest::FreshRuntimeUnmap
	                                                                                                      : CommandOriginGuest::UnmapMemory;
}

// FEX build: a fresh runtime commit skips its GPU unmap, a SendCommandSync made under the memory operation lock, when
// the renderer maps no byte of the chosen interval. The caller holds that lock: every MapMemory runs under it, and the only
// Subtract runs in an unmap whose sender holds it, so the answer holds until MapGpuRange publishes the interval. Every removal of a
// mapped range unmaps on the GPU thread first (FreeGuestMemory, UnmapMemoryOwner). A busy lock or an overlap keeps the unmap.
// No command runs, so no GPU code preparation is cancelled: its VM generation check (GpuCodeVmConflict) sees this disjoint add.
static bool SkipFreshGpuUnmap(uint64_t vaddr,uint64_t size) {
	if(!Common::GuestMemory::FexBuild || FreshGpuUnmapOrigin()!=CommandOriginGuest::FreshRuntimeUnmap || g_gpu_resources==nullptr || !IsGpuAddressRange(vaddr,size)) return false;
	const bool skip=g_gpu_resources->MappedRangesDisjoint(vaddr,size);
	static std::atomic<uint64_t> counts[2] {};
	// Bounded witness: the first four of each, then each power of two.
	if(const auto n=counts[skip].fetch_add(1,std::memory_order_relaxed)+1; n<=4 || std::has_single_bit(n))
		std::fprintf(stderr,"ALLOC_FAST %s=%llu range=%llx+%llx\n",skip ? "skipped" : "kept",(unsigned long long)n,(unsigned long long)vaddr,(unsigned long long)size);
	return skip;
}

// A guest protection change set `mode` on every host page of the range, which replaced the page
// watches of the GPU caches: a CPU write to watched memory no longer faulted and the GPU kept the
// old bytes. Watched pages get their watch back (write-watched: `mode` without write).
static void RestoreGpuWatches(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
	if (g_gpu_resources == nullptr || !IsGpuAddressRange(vaddr, size)) {
		return;
	}
	const auto pages = GetGpuResources().RestoreGuestProtection(vaddr, size, mode);
	// One console line at each power of two of the protection changes that restored watches.
	static std::atomic<uint32_t> s_changes {0};
	static std::atomic<uint64_t> s_pages {0};
	if (pages == 0) {
		return;
	}
	const auto total = s_pages.fetch_add(pages, std::memory_order_relaxed) + pages;
	if (const auto n = s_changes.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
		std::printf("Note: guest protection change kept GPU page watches (%u changes, %" PRIu64
		            " pages so far)\n",
		            n, total);
	}
}

// Returns the number of ranges.
static size_t UnmapGpuRangeBatch(const Graphics::RangeSet& set) {
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	set.ForEach([&ranges](uint64_t begin, uint64_t end) {
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
		if (g_test_gpu_range != nullptr) g_test_gpu_range(false, begin, end - begin);
#endif
		ranges.emplace_back(begin, end - begin);
	});
	if (g_gpu_resources != nullptr && !ranges.empty()) {
		GetGpuResources().UnmapMemoryBatch(ranges);
	}
	return ranges.size();
}

static bool DecodeMemoryProtection(int prot, VirtualMemory::Mode* mode) {
	EXIT_IF(mode == nullptr);

	constexpr int read_bits  = PROT_CPU_READ | PROT_GPU_READ | 0x40 | 0x100;
	constexpr int write_bits = PROT_CPU_WRITE | PROT_GPU_WRITE | 0x80 | 0x200;
	if ((prot & (read_bits | write_bits | PROT_CPU_EXEC)) == 0 && prot != 0) {
		return false;
	}

	// The host CPU also performs guest GPU, AMPR and ACP memory accesses.
	const bool host_write = (prot & write_bits) != 0;
	const bool host_read  = (prot & read_bits) != 0 || host_write;
	const bool cpu_exec   = (prot & PROT_CPU_EXEC) != 0;

	*mode = VirtualMemory::Mode::NoAccess;
	if (cpu_exec) {
		*mode = (host_write ? VirtualMemory::Mode::ExecuteReadWrite
		                    : (host_read ? VirtualMemory::Mode::ExecuteRead
		                                 : VirtualMemory::Mode::Execute));
	} else if (host_write) {
		*mode = VirtualMemory::Mode::ReadWrite;
	} else if (host_read) {
		*mode = VirtualMemory::Mode::Read;
	}

	return true;
}

static void CopyVirtualRangeName(char* dst, const char* name) {
	EXIT_IF(dst == nullptr);

	std::memset(dst, 0, KERNEL_MAXIMUM_NAME_LENGTH);

	if (name != nullptr) {
		std::strncpy(dst, name, KERNEL_MAXIMUM_NAME_LENGTH - 1);
	}
}

static bool VirtualRangesOverlap(uint64_t left_start, uint64_t left_size, uint64_t right_start,
                                 uint64_t right_size) {
	if (left_size == 0 || right_size == 0) {
		return false;
	}

	auto left_end = (UINT64_MAX - left_start < left_size ? UINT64_MAX : left_start + left_size);
	auto right_end =
	    (UINT64_MAX - right_start < right_size ? UINT64_MAX : right_start + right_size);

	return left_start < right_end && right_start < left_end;
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
static callback_func_t       g_test_before_guest_reserve = nullptr;
static callback_func_t       g_test_before_backing_map   = nullptr;
static callback_func_t       g_test_backing_read         = nullptr;
static int                   g_test_sparse_copy_cache_mode = -1; // -1 = KYTY_SPARSE_COPY_CACHE
static uint64_t              g_test_backing_bytes_zeroed = 0;
static std::atomic<uint64_t> g_test_free_range_visits {0};
static int                   g_test_vma_memo_mode = -1; // -1 = KYTY_VMA_MEMO
static std::atomic<uint64_t> g_test_vma_memo_hits {0};
#endif

// Ranges whose guest mapping is briefly absent while the emulator replaces it: on Windows the
// surviving parts of a file view split by a partial unmap (a view cannot be unmapped in part), and
// a guest MAP_FIXED over a mapping (unmapped, then mapped again). On the console these are atomic,
// so guest threads keep using the memory: a fault inside such a range waits until the mapping is
// back and is retried (WaitBackingRemap). Several replacements can run at once, and a fault can be
// handled just after its range is mapped again.
struct TransientUnmapWindow {
	std::atomic<uint64_t> id {0};
	std::atomic<uint64_t> start {0};
	std::atomic<uint64_t> end {0};
	std::atomic<int64_t>  closed_ns {0}; // 0 while the range is being remapped
	std::atomic<bool>     owned {false}; // an open Scope holds this entry
};

class TransientUnmapWindows {
	using Window = TransientUnmapWindow;

public:
	class Scope {
	public:
		Scope(uint64_t start, uint64_t end) noexcept: m_window(Open(start, end)) {}
		~Scope() {
			m_window->closed_ns.store(Now(), std::memory_order_release);
			m_window->owned.store(false, std::memory_order_release);
		}
		KYTY_CLASS_NO_COPY(Scope);

	private:
		Window* m_window;
	};

	// The newest recent range holding vaddr (0: none); waits while it is still being remapped.
	// open_only: only ranges still being remapped, not those mapped again in the last second.
	static uint64_t Wait(uint64_t vaddr, bool open_only) noexcept {
		constexpr int64_t Second  = 1000000000;
		uint64_t          matched = 0;
		for (auto& window: s_windows) {
			// The id names one opening of this entry (Open's seqlock): read it with the range until
			// both belong to the same opening. id 0 on an owned entry means Open is writing it.
			uint64_t id    = 0;
			uint64_t start = 0;
			uint64_t end   = 0;
			for (;;) {
				id    = window.id.load(std::memory_order_acquire);
				start = window.start.load(std::memory_order_relaxed);
				end   = window.end.load(std::memory_order_relaxed);
				std::atomic_thread_fence(std::memory_order_acquire);
				const bool stable = window.id.load(std::memory_order_relaxed) == id;
				if (stable && (id != 0 || !window.owned.load(std::memory_order_acquire))) {
					break;
				}
				std::this_thread::yield();
			}
			if (id == 0 || vaddr < start || vaddr >= end ||
			    (open_only && window.closed_ns.load(std::memory_order_acquire) != 0)) {
				continue;
			}
			const auto begin  = Now();
			int64_t    closed = 0;
			for (;;) {
				closed = window.closed_ns.load(std::memory_order_acquire);
				if (closed != 0) {
					break;
				}
				// Reuse needs the original Scope to have closed first.
				if (window.id.load(std::memory_order_acquire) != id) {
					closed = Now();
					break;
				}
				if (Now() - begin > Second * 10) {
					return 0; // never closed: report the fault
				}
				std::this_thread::yield();
			}
			// The fault may be handled after the mapping is already back.
			if (Now() - closed < Second) {
				matched = std::max(matched, id);
			}
		}
		return matched;
	}

private:
	// Claims an entry no open Scope holds; scopes span one remap, so one frees up shortly.
	static Window* Claim() noexcept {
		for (;;) {
			for (size_t i = 0; i < s_windows.size(); i++) {
				auto& window =
				    s_windows[s_next.fetch_add(1, std::memory_order_relaxed) % s_windows.size()];
				bool expected = false;
				if (window.owned.compare_exchange_strong(expected, true, std::memory_order_acquire)) {
					return &window;
				}
			}
			std::this_thread::yield();
		}
	}

	static Window* Open(uint64_t start, uint64_t end) noexcept {
		auto& window = *Claim();
		// Seqlock: id 0 while the range changes, then the new id publishes the range.
		window.id.store(0, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		window.closed_ns.store(0, std::memory_order_relaxed);
		window.start.store(start, std::memory_order_relaxed);
		window.end.store(end, std::memory_order_relaxed);
		window.id.store(s_opened.fetch_add(1, std::memory_order_relaxed) + 1,
		                std::memory_order_seq_cst);
		return &window;
	}

	static int64_t Now() noexcept {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
		           std::chrono::steady_clock::now().time_since_epoch())
		    .count();
	}

	inline static std::array<Window, 64> s_windows {};
	inline static std::atomic<uint32_t>  s_next {0};
	inline static std::atomic<uint64_t>  s_opened {0};
};

static void RestoreBackingProtection(uint64_t vaddr, uint64_t size) noexcept {
	if (g_gpu_resources != nullptr && size != 0) {
		g_gpu_resources->RestorePageProtection(vaddr, size);
	}
	if (size != 0) {
		LOGF("Memory: partial unmap remapped 0x%016" PRIx64 " size 0x%" PRIx64 ", watch protection restored\n",
		     vaddr, size);
	}
}

bool WaitBackingRemap(uint64_t vaddr, bool recent) noexcept {
	const auto window = TransientUnmapWindows::Wait(vaddr, !recent);
	if (window == 0) {
		return false;
	}
	// A page that keeps faulting after it was mapped again is a real access violation.
	constexpr uint32_t    MaxRetries  = 16;
	thread_local uint64_t last_page   = 0;
	thread_local uint64_t last_window = 0;
	thread_local uint32_t retries     = 0;
	const auto            page        = vaddr & ~uint64_t {0x3fff};
	retries     = page == last_page && window == last_window ? retries + 1 : 1;
	last_page   = page;
	last_window = window;
	if (retries > MaxRetries) {
		return false;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
		LOGF("Memory: retried a guest access to 0x%016" PRIx64
		     " made while its mapping was being replaced\n",
		     vaddr);
	}
	return true;
}

#if defined(KYTY_FEX_GUEST)
// This thread runs an effect under the exclusive GuestAddressSpace mutex (AgcSetFlipPublication).
static thread_local bool t_address_space_exclusive = false;
#endif
#if defined(KYTY_FEX_GUEST)
extern "C" bool kyty_guest_copy_fixup(void* dst, const void* src, uint64_t bytes);
// guest_identity: a copy of guest bytes that never faults (the address-space locks may be held). Whole 4-byte words
// go through the fault-fixup copy (no system call); otherwise, or when it fails, the Mach copy goes page by page and names
// the first page the CPU cannot read now in *unreadable.
static bool CopyGuestNoFault(uint8_t* destination, uint64_t address, uint64_t size, uint64_t* unreadable) {
	if (size % 4 == 0 && kyty_guest_copy_fixup(destination, reinterpret_cast<const void*>(Common::GuestMemory::HostAddress(address, size)), size)) {
		return true;
	}
	constexpr uint64_t HostPage = 0x4000;
	for (uint64_t done = 0; done < size;) {
		const auto     bytes = std::min(size - done, HostPage - (address + done) % HostPage);
		mach_vm_size_t got   = 0;
		if (mach_vm_read_overwrite(mach_task_self(), Common::GuestMemory::HostAddress(address + done, bytes), bytes,
		                           reinterpret_cast<mach_vm_address_t>(destination + done), &got) != KERN_SUCCESS || got != bytes) {
			*unreadable = address + done;
			return false;
		}
		done += bytes;
	}
	return true;
}
#endif

// The searches of the direct memory views, by physical range (PhysicalMemory::FindMappings) and by address
// (GuestBackingStore::UnmapRanges): totals since start, with KYTY_PERF_STATS=1 (PERF view_index).
struct ViewSearchStats {
	std::atomic<uint64_t> calls, visited, ns, checked;
};
static ViewSearchStats g_view_search;

// KYTY_VIEW_INDEX: 1 (default) answers those searches from the views near the range instead of walking every view. 2 does both,
// exits on a difference and returns the walk's answer. 0 walks. Read once: the index is kept from the first
// map on. In-session A/B: KYTY_AB_FLAG=view_index (arm 0 walks).
static int ViewIndexMode() {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_VIEW_INDEX");
		return value != nullptr ? static_cast<int>(std::strtol(value, nullptr, 10)) : 1;
	}();
	return mode;
}
static bool ViewIndexAnswers() {
	return ViewIndexMode() == 1 && !Graphics::PerfStats::AbOff("view_index");
}

class ViewSearch final {
public:
	ViewSearch() {
		if (Graphics::PerfStats::Enabled()) {
			m_start = std::chrono::steady_clock::now();
		}
	}
	~ViewSearch() {
		if (m_start == std::chrono::steady_clock::time_point {}) {
			return;
		}
		const auto elapsed = std::chrono::steady_clock::now() - m_start;
		g_view_search.calls.fetch_add(1, std::memory_order_relaxed);
		g_view_search.visited.fetch_add(visited, std::memory_order_relaxed);
		g_view_search.ns.fetch_add(
		    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),
		    std::memory_order_relaxed);
	}
	ViewSearch(const ViewSearch&)            = delete;
	ViewSearch& operator=(const ViewSearch&) = delete;

	uint64_t visited = 0; // views looked at

private:
	std::chrono::steady_clock::time_point m_start {};
};

#include "memoryAddressSpace.inc"

enum class VirtualRangeType {
	Reserved,
	Prt,
	PoolReserved,
	Direct,
	Flexible,
	Pooled,
	Stack,
	Code,
	Runtime,
	JsonProjection,
};

static bool IsReservedRangeType(VirtualRangeType type) {
	return type == VirtualRangeType::Reserved || type == VirtualRangeType::Prt ||
	       type == VirtualRangeType::PoolReserved;
}

static bool IsPooledRangeType(VirtualRangeType type) {
	return type == VirtualRangeType::Pooled || type == VirtualRangeType::PoolReserved;
}

static bool IsCommittedRangeType(VirtualRangeType type) {
	return !IsReservedRangeType(type);
}

// KYTY_VMA_MEMO: 1 (default) answers IsVirtualAddressKnown and ClampRangeSize from the thread's
// recently found ranges, without the lock, while no range edit ran since. 0 always searches the
// range map under its lock. 2 also redoes each memo answer under the lock, exits on a difference and
// counts hits and misses. Read once. In-session A/B: KYTY_AB_FLAG=vma_memo (arm 0 searches the map).
static int VmaMemoMode() {
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
	if (g_test_vma_memo_mode >= 0) {
		return g_test_vma_memo_mode;
	}
#endif
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_VMA_MEMO");
		const int   m = value == nullptr ? 1 : static_cast<int>(std::strtol(value, nullptr, 10));
		// Two threads may make the first call at once: the flag keeps the log line single.
		static std::atomic<bool> logged {false};
		if (value != nullptr && !logged.exchange(true)) {
			std::printf("KYTY_VMA_MEMO=%d: per-thread range lookup memo %s\n", m, m != 0 ? "on" : "off");
			std::fflush(stdout);
		}
		return m;
	}));
	return mode;
}

// Bumped by every range-map edit (and by each new map), under the map lock, so a memo slot whose
// generation is still current describes the map as it is now.
static std::atomic<uint64_t> g_vma_generation {1};
// The same for the PhysicalMemory mappings (Map, Unmap), under its mutex, before they change: the sole view memo of
// GpuCodeSoleViewDirect keys its other-view verdicts on both.
static std::atomic<uint64_t> g_physical_mapping_edits {1};

struct VmaMemo {
	struct Slot {
		const void* owner      = nullptr;
		uint64_t    generation = 0;
		uint64_t    start      = 0;
		uint64_t    end        = 0;
		bool        committed  = false;
	};
	static constexpr uint32_t Ways = 4;
	Slot                      slots[Ways];
	uint32_t                  next = 0;
};
static thread_local VmaMemo t_vma_memo;

#if defined(KYTY_FEX_GUEST)
static uint64_t g_vm_generation=1;
static bool g_vm_pending=false;
static thread_local bool g_vm_runtime=false,g_vm_private_page=false;
static std::vector<std::pair<uint64_t,uint64_t>> g_vm_added;
#endif

static void OperationEditWitness();
#if defined(KYTY_FEX_GUEST)
// X86ModelVmRead: the guest wait-word list (GuestWaitWord::s_waiters) once its edits hold the operation
// mutex shared. Leaf: taken last, under nothing but that shared hold, or under VirtualRanges::m_mutex by InvalidateWaitWords.
static std::mutex g_wait_words_mutex;
#endif
class VirtualRanges {
#if defined(KYTY_FEX_GUEST)
	friend class FiberMemoryGuard;
#endif
public:
	struct Range {
		uint64_t         start          = 0;
		uint64_t         size           = 0;
		uint64_t         offset         = 0;
		int              protection     = 0;
		int              memory_type    = 0;
		VirtualRangeType type           = VirtualRangeType::Reserved;
		bool             disallow_merge = false;
		bool             gpu_excluded   = false;
		char             name[KERNEL_MAXIMUM_NAME_LENGTH];
	};

	// A new map at a freed one's address must not reuse that map's memo slots.
	VirtualRanges() { Edited(); }
#if defined(KYTY_FEX_GUEST)
	struct GpuCodeVmChange {
		uint64_t generation = 0, start = 0, size = 0;
		bool may_change_direct = false;
		bool guard_only = false;
	};

	// The caller holds the catalogue mutex and the GPU code memory authority.
	// direct_by_alias: a Direct change outside [start,size) is judged, like a guard, against the complete current views.
	std::optional<GpuCodeVmChange> GpuCodeVmConflict(uint64_t expected, uint64_t current, uint64_t start, uint64_t size, std::span<const DirectCpuAlias> capture_aliases = {}, bool direct_by_alias = false) const {
		if (expected >= current || current - expected > m_gpu_code_vm_changes.size()) return GpuCodeVmChange{};
		for (uint64_t i = 1; i <= current - expected; ++i) {
			const auto generation = expected + i;
			const auto& change = m_gpu_code_vm_changes[generation % m_gpu_code_vm_changes.size()];
			if (change.generation != generation) return GpuCodeVmChange{};
			if (!change.size || change.size > UINT64_MAX - change.start ||
			    VirtualRangesOverlap(start, size, change.start, change.size)) return change;
			if (change.may_change_direct && ((!change.guard_only && !direct_by_alias) || capture_aliases.empty() ||
			    std::ranges::any_of(capture_aliases, [&](const DirectCpuAlias& alias) {
				    return VirtualRangesOverlap(alias.address, alias.size, change.start, change.size);
			    }))) return change;
		}
		return std::nullopt;
	}
#endif

	bool Add(uint64_t start, uint64_t size, uint64_t offset, int protection, int memory_type,
	         VirtualRangeType type, const char* name, bool disallow_merge = false, bool gpu_excluded = false) {
		Common::LockGuard lock(m_mutex);
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, type == VirtualRangeType::Direct);
#endif

		if (start == 0 || size == 0 || size > UINT64_MAX - start) {
			return false;
		}
		auto position = LowerBound(start);
		if ((position != m_ranges.end() &&
		     VirtualRangesOverlap(start, size, position->second.start, position->second.size)) ||
		    (position != m_ranges.begin() &&
		     VirtualRangesOverlap(start, size, std::prev(position)->second.start,
		                          std::prev(position)->second.size))) {
			return false;
		}

		Range r {};
		r.start          = start;
		r.size           = size;
		r.offset         = offset;
		r.protection     = protection;
		r.memory_type    = memory_type;
		r.type           = type;
		r.disallow_merge = disallow_merge;
		r.gpu_excluded   = gpu_excluded;
		CopyVirtualRangeName(r.name, name);
		MergeAroundUnlocked(m_ranges.emplace_hint(position, start, r));
		return true;
	}

	bool TryAddUntil(uint64_t start, uint64_t size, uint64_t offset, int protection, int memory_type,
	                 VirtualRangeType type, const char* name, bool disallow_merge, bool gpu_excluded,
	                 std::chrono::steady_clock::time_point deadline) {
		if (!TryLockUntil(deadline)) {
			return false;
		}
		struct ScopedUnlock {
			Common::Mutex& m;
			~ScopedUnlock() { m.Unlock(); }
		} unlock {m_mutex};
		return Add(start, size, offset, protection, memory_type, type, name, disallow_merge, gpu_excluded);
	}

	bool Remove(uint64_t start, uint64_t size) {
		Common::LockGuard lock(m_mutex);
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, HasDirectInSpanUnlocked(start, size));
#endif

		auto position = m_ranges.find(start);
		const bool exact = position != m_ranges.end() && position->second.size == size;
		if (exact) m_ranges.erase(position);
		const bool removed = exact || RemoveUnlocked(start,size);
#if defined(KYTY_FEX_GUEST)
		if (removed) InvalidateWaitWords(start,size);
#endif
		return removed;
	}

	bool HasOverlap(uint64_t start, uint64_t size) {
		Common::LockGuard lock(m_mutex);

		return FindOverlap(start, size) != nullptr;
	}

	bool QueryOverlap(uint64_t start, uint64_t size, Range* out) {
		EXIT_IF(out == nullptr);
		Common::LockGuard lock(m_mutex);

		const auto* overlap = FindOverlap(start, size);
		if (overlap == nullptr) {
			return false;
		}
		*out = *overlap;
		return true;
	}

	bool TryQueryOverlapUntil(uint64_t start, uint64_t size, Range* out,
	                          std::chrono::steady_clock::time_point deadline, bool* overlapped) {
		EXIT_IF(out == nullptr || overlapped == nullptr);
		if (!TryLockUntil(deadline)) {
			return false;
		}
		struct ScopedUnlock {
			Common::Mutex& m;
			~ScopedUnlock() { m.Unlock(); }
		} unlock {m_mutex};
		const auto* overlap = FindOverlap(start, size);
		if (overlap == nullptr) {
			*overlapped = false;
			return true;
		}
		*out        = *overlap;
		*overlapped = true;
		return true;
	}

	bool ReplaceSpan(uint64_t start, uint64_t size, VirtualRangeType expected_type, uint64_t offset,
	                 int protection, int memory_type, VirtualRangeType type, const char* name,
	                 bool disallow_merge = false) {
		Common::LockGuard lock(m_mutex);
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, expected_type == VirtualRangeType::Direct || type == VirtualRangeType::Direct);
#endif

		if (start == 0 || size == 0 || size > UINT64_MAX - start) {
			return false;
		}

		auto       current = start;
		const auto end     = start + size;
		for (auto candidate = FindContaining(start); current < end; ++candidate) {
			if (candidate == m_ranges.end() || candidate->second.start > current ||
			    candidate->second.type != expected_type) {
				return false;
			}
			current = std::min(end, End(candidate->second.start, candidate->second.size));
		}

		Range replacement {};
		replacement.start          = start;
		replacement.size           = size;
		replacement.offset         = offset;
		replacement.protection     = protection;
		replacement.memory_type    = memory_type;
		replacement.type           = type;
		replacement.disallow_merge = disallow_merge;
		CopyVirtualRangeName(replacement.name, name);
		// Validation precedes all mutations. Keep the first node for the replacement so
		// replacing an existing arena does not allocate another tree node.
		auto first = SplitAtUnlocked(start);
		auto last  = SplitAtUnlocked(end);
		for (auto it = std::next(first); it != last;) {
			it = m_ranges.erase(it);
		}
		first->second = replacement;
#if defined(KYTY_FEX_GUEST)
		InvalidateWaitWords(start,size);
#endif
		MergeAroundUnlocked(first);
		return true;
	}

	void Rename(uint64_t start, uint64_t size, const char* name) {
		Common::LockGuard lock(m_mutex);
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, false);
#endif

		auto position = m_ranges.find(start);
		if (position != m_ranges.end() && position->second.size == size) {
			if (position->second.type == VirtualRangeType::JsonProjection || position->second.gpu_excluded) return;
			CopyVirtualRangeName(position->second.name, name);
			MergeAroundUnlocked(position);
			return;
		}
		auto first = FindContaining(start);
		if (first == m_ranges.end()) first = LowerBound(start);
		for (auto it = first; it != m_ranges.end() && it->second.start < End(start, size); ++it) {
			if (it->second.type == VirtualRangeType::JsonProjection || it->second.gpu_excluded) return;
		}
		EditUnlocked(start, size, [name](Range* r) { CopyVirtualRangeName(r->name, name); });
	}

#if defined(KYTY_FEX_GUEST)
	bool RenameWholeDirect(uint64_t start, uint64_t size, const char* name) {
		Common::LockGuard lock(m_mutex);
		auto it=m_ranges.find(start);
		if (it==m_ranges.end() || it->second.size!=size || it->second.type!=VirtualRangeType::Direct) return false;
		// Invalidate VM readers without splitting/merging GPU-facing catalogue entries.
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start,size,false);
#endif
		CopyVirtualRangeName(it->second.name,name);
		return true;
	}
#endif

	void Protect(uint64_t start, uint64_t size, int protection, [[maybe_unused]] bool guard_only = false) {
		Common::LockGuard lock(m_mutex);
		Edited();
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, HasDirectInSpanUnlocked(start, size), guard_only);
#endif

		EditUnlocked(start, size, [protection](Range* r) { r->protection = protection; });
	}

	bool Query(uint64_t addr, int flags, Range* out) {
		EXIT_IF(out == nullptr);

		Common::LockGuard lock(m_mutex);

		auto next = m_ranges.upper_bound(addr);
		if (next != m_ranges.begin()) {
			auto current = std::prev(next);
			if (addr < End(current->second.start, current->second.size)) {
				*out = current->second;
				return true;
			}
		}
		if (flags != 1 || next == m_ranges.end()) {
			return false;
		}

		*out = next->second;
		return true;
	}

	// Ranges overlapping the span, clipped to it; holes are skipped. Returns the bytes covered, 0 once
	// more than `limit` fragments would be needed.
	uint64_t QueryFragments(uint64_t start, uint64_t size, std::vector<Range>* out, size_t limit = SIZE_MAX, bool* limit_reached = nullptr) {
		EXIT_IF(out == nullptr);

		Common::LockGuard lock(m_mutex);
		out->clear();
		const auto end     = End(start, size);
		uint64_t   covered = 0;
		auto       it      = FindContaining(start);
		if (it == m_ranges.end()) {
			it = m_ranges.upper_bound(start);
		}
		for (; it != m_ranges.end() && it->second.start < end; ++it) {
			const auto& range = it->second;
			Range       part  = range;
			part.start        = std::max(start, range.start);
			part.size         = std::min(end, End(range.start, range.size)) - part.start;
			if (part.type == VirtualRangeType::Direct) {
				part.offset += part.start - range.start;
			}
			if (out->size() == limit) {
				if (limit_reached != nullptr) {
					*limit_reached = true;
				}
				out->clear();
				return 0;
			}
			covered += part.size;
			out->push_back(part);
		}
		return covered;
	}

	// Fragments of a span with no holes, at most `limit` of them.
	bool QuerySpan(uint64_t start, uint64_t size, std::vector<Range>* out, size_t limit = SIZE_MAX) {
		if (start == 0 || size == 0 || size > UINT64_MAX - start ||
		    QueryFragments(start, size, out, limit) != size) {
			out->clear();
			return false;
		}
		return true;
	}

	bool TryQuerySpanUntil(uint64_t start, uint64_t size, std::vector<Range>* out,
	                       std::chrono::steady_clock::time_point deadline, bool* found,
	                       size_t limit = SIZE_MAX) {
		EXIT_IF(out == nullptr || found == nullptr);
		if (!TryLockUntil(deadline)) {
			out->clear();
			*found = false;
			return false;
		}
		struct ScopedUnlock {
			Common::Mutex& m;
			~ScopedUnlock() { m.Unlock(); }
		} unlock {m_mutex};
		*found = QuerySpan(start, size, out, limit);
		return true;
	}

	// QueryFragments under the same bounded wait: false when the table stays busy past the deadline.
	bool TryQueryFragmentsUntil(uint64_t start, uint64_t size, std::vector<Range>* out, std::chrono::steady_clock::time_point deadline) {
		EXIT_IF(out == nullptr);
		if (!TryLockUntil(deadline)) {
			out->clear();
			return false;
		}
		struct ScopedUnlock {
			Common::Mutex& m;
			~ScopedUnlock() { m.Unlock(); }
		} unlock {m_mutex};
		QueryFragments(start, size, out);
		return true;
	}

	// Query(addr, 0, ...) != false, through the thread's memo when KYTY_VMA_MEMO is on.
	bool IsKnown(uint64_t addr) {
		const int mode = MemoMode();
		if (mode != 0) {
			if (const auto generation = MemoFind(addr, 1, false); generation != 0) {
				if (mode == 2) {
					Common::LockGuard lock(m_mutex);
					EXIT_IF(Generation() == generation && FindContaining(addr) == m_ranges.end());
					MemoChecked(true);
				}
				return true;
			}
			if (mode == 2) {
				MemoChecked(false);
			}
		}
		Common::LockGuard lock(m_mutex);
		auto              vma = FindContaining(addr);
		if (vma == m_ranges.end()) {
			return false;
		}
		if (mode != 0) {
			MemoRemember(vma->second);
		}
		return true;
	}

	uint64_t ClampRangeSize(uint64_t virtual_addr, uint64_t size, bool span_holes) {
		const int mode = MemoMode();
		if (mode != 0 && virtual_addr != 0 && size != 0 && size <= UINT64_MAX - virtual_addr) {
			// The span lies inside one committed range: the walk below would return size.
			if (const auto generation = MemoFind(virtual_addr, size, true); generation != 0) {
				if (mode == 2) {
					EXIT_IF(ClampRangeSizeLocked(virtual_addr, size, false, generation, span_holes) != size);
					MemoChecked(true);
				}
				return size;
			}
			if (mode == 2) {
				MemoChecked(false);
			}
		}
		return ClampRangeSizeLocked(virtual_addr, size, mode != 0, 0, span_holes);
	}

	// check_generation != 0 (mode 2): returns size if the map changed since that generation.
	uint64_t ClampRangeSizeLocked(uint64_t virtual_addr, uint64_t size, bool remember,
	                              uint64_t check_generation, bool span_holes) {
		Common::LockGuard lock(m_mutex);

		if (check_generation != 0 && Generation() != check_generation) {
			return size;
		}
		if (virtual_addr == 0 || size == 0 || size > UINT64_MAX - virtual_addr) {
			return 0;
		}

		auto vma = FindContaining(virtual_addr);
		if (vma == m_ranges.end() || !IsCommittedRangeType(vma->second.type)) {
			return 0;
		}
		if (remember) {
			MemoRemember(vma->second);
		}
		if (span_holes) {
			// The last committed range starting inside the span; vma stops the walk.
			auto last = m_ranges.lower_bound(virtual_addr + size);
			do {
				--last;
			} while (!IsCommittedRangeType(last->second.type));
			return std::min(End(last->second.start, last->second.size) - virtual_addr, size);
		}
		const auto vma_end = End(vma->second.start, vma->second.size);

		uint64_t clamped_size = std::min(size, vma_end - virtual_addr);
		uint64_t expected     = virtual_addr + clamped_size;
		++vma;

		while (vma != m_ranges.end() && vma->second.start == expected &&
		       IsCommittedRangeType(vma->second.type) && clamped_size < size) {
			const auto chunk = std::min(size - clamped_size, vma->second.size);
			clamped_size += chunk;
			expected += chunk;
			++vma;
		}

		return clamped_size;
	}

	Common::Mutex& GetGpuCodeMutex() { return m_mutex; }
	size_t GpuCodeRangeCount() const { return m_ranges.size(); }
	std::vector<Range> SnapshotGuest() {
		Common::LockGuard lock(m_mutex);
		std::vector<Range> snapshot;
		snapshot.reserve(m_ranges.size());
		for (const auto& [_, range]: m_ranges) snapshot.push_back(range);
		return snapshot;
	}
#if defined(KYTY_FEX_GUEST)
	Common::Mutex& GetMutexGuest() { return m_mutex; }
	bool ExactIndex(uint64_t start, uint64_t size, size_t* index) {
		auto it=m_ranges.find(start);
		if (it==m_ranges.end() || it->second.size!=size) return false;
		// The contract's opaque index is a stable map key, retained under the catalogue mutex.
		*index=static_cast<size_t>(start);
		return true;
	}
	void RenameExactUnlocked(size_t index, const char* copy) noexcept {
		auto it=m_ranges.find(index);
		EXIT_IF(it==m_ranges.end());
		Edited();
#if defined(KYTY_FEX_GUEST)
		const auto start=it->second.start,size=it->second.size;
#endif
		std::memcpy(it->second.name,copy,KERNEL_MAXIMUM_NAME_LENGTH);
		MergeAroundUnlocked(it);
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(start, size, false);
#endif
	}
	void ProtectExactDirectGuardUnlocked(size_t index,int prot) noexcept {
		auto it=m_ranges.find(index);
		EXIT_IF(it==m_ranges.end() || it->second.type!=VirtualRangeType::Direct);
		Edited();
		auto& range=it->second;
		range.protection=prot;
#if defined(KYTY_FEX_GUEST)
		RecordGpuCodeVmChange(range.start,range.size,true);
#endif
	}
#endif
#if defined(KYTY_FEX_GUEST)
	using ProtectionPlan=std::map<uint64_t,Range>;
	ProtectionPlan PrepareProtection(uint64_t start, uint64_t size, int protection) {
		Common::LockGuard lock(m_mutex);
		VirtualRanges next;
		next.m_ranges=m_ranges;
		next.EditUnlocked(start,size,[protection](Range* range) { range->protection=protection; });
		return std::move(next.m_ranges);
	}
	void CommitProtection(ProtectionPlan& prepared, uint64_t start, uint64_t size) noexcept {
		Common::LockGuard lock(m_mutex);
		// The plan's own VirtualRanges bumped the generation when it was prepared, not now.
		Edited();
		const bool may_change_direct=HasDirectInSpanUnlocked(start, size);
		m_ranges.swap(prepared);
		RecordGpuCodeVmChange(start, size, may_change_direct);
	}
#endif
	struct PageTables {
		uint64_t cpu = 0;
		uint64_t gpu = 0;
	};

	PageTables CountPageTables() {
		Common::LockGuard lock(m_mutex);
		PageTables tables;
		Range      direct {};
		uint64_t   next_cpu       = 0;
		uint64_t   next_gpu       = 0;
		uint64_t   next_directory = 0;
		const auto count_new      = [](const Range& range, uint64_t granularity, uint64_t& next) {
			const auto first = std::max(range.start / granularity, next);
			next             = std::max(next, (End(range.start, range.size) - 1) / granularity + 1);
			return next - first;
		};
		for (const auto& [start, range]: m_ranges) {
			if (!IsCommittedRangeType(range.type)) {
				continue;
			}
			tables.cpu += count_new(range, PAGE_TABLE_GRANULARITY, next_cpu);
			if ((range.protection & (PROT_GPU_READ | PROT_GPU_WRITE)) == 0) {
				continue;
			}
			tables.gpu += count_new(range, PAGE_DIRECTORY_GRANULARITY, next_directory) +
			              count_new(range, PAGE_TABLE_GRANULARITY, next_gpu);
			if (ContinuesDirectMemory(direct, range)) {
				direct.size += range.size;
			} else {
				tables.gpu -= CountLargePages(direct);
				direct = range;
			}
		}
		tables.gpu -= CountLargePages(direct);
		return tables;
	}

private:
	static uint64_t End(uint64_t start, uint64_t size) {
		return (UINT64_MAX - start < size ? UINT64_MAX : start + size);
	}

	static int MemoMode() {
		// The flag name is compared once, so both A/B arms pay the same per-lookup cost.
		static std::atomic<int64_t> driven_once {Common::OnceUnset};
		const auto driven = static_cast<bool>(Common::Once(driven_once, [] {
			const char* flag = std::getenv("KYTY_AB_FLAG");
			return flag != nullptr && std::strcmp(flag, "vma_memo") == 0;
		}));
		const int mode = VmaMemoMode();
		return mode != 0 && driven && Libs::Graphics::PerfStats::AbArmOff() ? 0 : mode;
	}

	static uint64_t Generation() { return g_vma_generation.load(std::memory_order_acquire); }

	// Called with m_mutex held by every edit, so a slot taken under the lock at this generation
	// stays exact until the next edit starts.
	static void Edited() {
		OperationEditWitness();
		g_vma_generation.fetch_add(1, std::memory_order_acq_rel);
	}

	// Generation of a current slot holding [addr, addr + size) (committed if asked), else 0.
	uint64_t MemoFind(uint64_t addr, uint64_t size, bool committed) const {
		const auto generation = Generation();
		for (const auto& slot: t_vma_memo.slots) {
			if (slot.owner == this && slot.generation == generation && addr >= slot.start &&
			    addr < slot.end && size <= slot.end - addr && (slot.committed || !committed)) {
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
				g_test_vma_memo_hits++;
#endif
				return generation;
			}
		}
		return 0;
	}

	// Under m_mutex.
	void MemoRemember(const Range& range) const {
		auto& memo = t_vma_memo;
		// Refresh the slot of the same range (a span across two ranges misses and remembers the first
		// one on every call), so it does not push out the other ranges.
		VmaMemo::Slot* same = nullptr;
		for (auto& s: memo.slots) {
			if (s.owner == this && s.start == range.start) {
				same = &s;
			}
		}
		auto& slot      = same != nullptr ? *same : memo.slots[memo.next++ % VmaMemo::Ways];
		slot.owner      = this;
		slot.generation = g_vma_generation.load(std::memory_order_relaxed);
		slot.start      = range.start;
		slot.end        = End(range.start, range.size);
		slot.committed  = IsCommittedRangeType(range.type);
	}

	// Mode 2: counts memo hits (checked under the lock) and misses, printed every 2^20 lookups.
	void MemoChecked(bool hit) {
		const auto missed =
		    hit ? m_memo_missed.load(std::memory_order_relaxed)
		        : m_memo_missed.fetch_add(1, std::memory_order_relaxed) + 1;
		const auto n = m_memo_checked.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((n & 0xfffff) == 0) {
			std::printf("KYTY_VMA_MEMO=2: %" PRIu64 " lookups, %" PRIu64 " memo answers checked, %" PRIu64
			            " misses\n",
			            n, n - std::min(missed, n), missed);
			std::fflush(stdout);
		}
	}

	bool TryLockUntil(std::chrono::steady_clock::time_point deadline) {
		if (deadline == std::chrono::steady_clock::time_point::max()) {
			m_mutex.Lock();
			return true;
		}
		while (!m_mutex.TryLock()) {
			if (std::chrono::steady_clock::now() >= deadline) return false;
			std::this_thread::yield();
		}
		if (std::chrono::steady_clock::now() >= deadline) {
			m_mutex.Unlock();
			return false;
		}
		return true;
	}

	static bool SameMergeKey(const Range& left, const Range& right) {
		if (left.disallow_merge || right.disallow_merge || left.gpu_excluded || right.gpu_excluded ||
		    left.type == VirtualRangeType::Direct || right.type == VirtualRangeType::Direct) {
			return false;
		}

		return left.type == right.type && left.protection == right.protection &&
		       left.memory_type == right.memory_type &&
		       std::strncmp(left.name, right.name, KERNEL_MAXIMUM_NAME_LENGTH) == 0;
	}

	// Keys are range starts; ranges are nonempty, non-overlapping and locally coalesced.
	// A tree avoids shifting unrelated ranges when streaming edits split or remove an arena.
	using RangeMap = std::map<uint64_t, Range>;
	using Iterator = RangeMap::iterator;

	Iterator LowerBound(uint64_t start) { return m_ranges.lower_bound(start); }

	Iterator FindContaining(uint64_t address) {
		auto next = m_ranges.upper_bound(address);
		if (next == m_ranges.begin()) {
			return m_ranges.end();
		}
		auto current = std::prev(next);
		return address < End(current->second.start, current->second.size) ? current
		                                                                  : m_ranges.end();
	}

	static bool CanMerge(const Range& left, const Range& right) {
		return End(left.start, left.size) == right.start && SameMergeKey(left, right);
	}

	static bool ContinuesDirectMemory(const Range& left, const Range& right) {
		constexpr int gpu_access = PROT_GPU_READ | PROT_GPU_WRITE;
		return left.type == VirtualRangeType::Direct && right.type == VirtualRangeType::Direct &&
		       End(left.start, left.size) == right.start &&
		       left.offset + left.size == right.offset && left.memory_type == right.memory_type &&
		       (left.protection & gpu_access) == (right.protection & gpu_access);
	}

	static uint64_t CountLargePages(const Range& range) {
		if (range.type != VirtualRangeType::Direct ||
		    range.start % PAGE_TABLE_GRANULARITY != range.offset % PAGE_TABLE_GRANULARITY) {
			return 0;
		}
		const auto first = (range.start + PAGE_TABLE_GRANULARITY - 1) / PAGE_TABLE_GRANULARITY;
		const auto end   = End(range.start, range.size) / PAGE_TABLE_GRANULARITY;
		return end > first ? end - first : 0;
	}

	Iterator MergeNextUnlocked(Iterator left, Iterator right) {
		left->second.size += right->second.size;
		return m_ranges.erase(right);
	}

	void MergeAroundUnlocked(Iterator current) {
		if (current != m_ranges.begin()) {
			auto previous = std::prev(current);
			if (CanMerge(previous->second, current->second)) {
				MergeNextUnlocked(previous, current);
				current = previous;
			}
		}
		for (auto next = std::next(current); next != m_ranges.end();) {
			if (!CanMerge(current->second, next->second)) {
				break;
			}
			next = MergeNextUnlocked(current, next);
		}
	}

	Iterator SplitAtUnlocked(uint64_t address) {
		auto position = LowerBound(address);
		if (position != m_ranges.begin()) {
			auto&      previous     = std::prev(position)->second;
			const auto previous_end = End(previous.start, previous.size);
			if (previous.start < address && address < previous_end) {
				Range right = previous;
				right.start = address;
				right.size  = previous_end - address;
				if (right.type == VirtualRangeType::Direct) {
					right.offset += address - previous.start;
				}
				position = m_ranges.emplace_hint(position, address, right);
				previous.size = address - previous.start;
			}
		}
		return position;
	}

	void MergeSpanUnlocked(Iterator first, Iterator last) {
		if (first == last) {
			return;
		}
		// Include both neighbors. The right neighbor itself can be erased by a merge,
		// so the sentinel must be the node after it, which this loop never touches.
		const auto stop = last == m_ranges.end() ? last : std::next(last);
		if (first != m_ranges.begin()) {
			--first;
		}
		for (auto next = std::next(first); next != stop;) {
			if (CanMerge(first->second, next->second)) {
				next = MergeNextUnlocked(first, next);
			} else {
				first = next++;
			}
		}
	}

	template <typename EditFunc>
	void EditUnlocked(uint64_t start, uint64_t size, EditFunc edit) {
		if (size == 0) {
			return;
		}
		auto first = SplitAtUnlocked(start);
		auto last  = SplitAtUnlocked(End(start, size));
		for (auto it = first; it != last; ++it) {
			edit(&it->second);
		}
		MergeSpanUnlocked(first, last);
	}

	bool RemoveUnlocked(uint64_t start, uint64_t size) {
		if (size == 0) {
			return false;
		}
		auto first = SplitAtUnlocked(start);
		auto last  = SplitAtUnlocked(End(start, size));
		if (first == last) {
			return false;
		}
		while (first != last) {
			first = m_ranges.erase(first);
		}
		// Removal leaves an address gap, so it cannot make surviving ranges mergeable.
		return true;
	}

	Range* FindOverlap(uint64_t start, uint64_t size) {
		auto position = LowerBound(start);
		if (position != m_ranges.end() &&
		    VirtualRangesOverlap(start, size, position->second.start, position->second.size)) {
			return &position->second;
		}
		if (position != m_ranges.begin()) {
			auto previous = std::prev(position);
			if (VirtualRangesOverlap(start, size, previous->second.start, previous->second.size)) {
				return &previous->second;
			}
		}
		return nullptr;
	}

#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
	// Remove and ReplaceSpan hold the memory operation lock, as do the waiter list edits; Read checks m_replaced lock-free.
	static void InvalidateWaitWords(uint64_t start,uint64_t size) noexcept {
		// Bit 32768: the list edits hold the operation mutex shared, which this edit's exclusive hold already excludes; the leaf
		// lock covers an edit made without it.
		std::unique_lock list(g_wait_words_mutex,std::defer_lock);
		if (Common::GuestMemory::X86ModelVmRead()) list.lock();
		for (auto* waiter=GuestWaitWord::s_waiters; waiter; waiter=waiter->m_next) {
			if (VirtualRangesOverlap(start,size,waiter->m_guest,sizeof(uint64_t))) waiter->m_replaced.store(true,std::memory_order_release);
		}
	}
#endif
	void RecordGpuCodeVmChange(uint64_t start, uint64_t size, bool may_change_direct, bool guard_only = false) noexcept {
		const auto generation = ++g_vm_generation;
		m_gpu_code_vm_changes[generation % m_gpu_code_vm_changes.size()] = {generation, start, size, may_change_direct, guard_only};
	}

	bool HasDirectInSpanUnlocked(uint64_t start, uint64_t size) {
		auto position = LowerBound(start);
		if (position != m_ranges.begin()) --position;
		for (; position != m_ranges.end() && position->second.start < End(start, size); ++position) {
			const auto& range = position->second;
			if (range.type == VirtualRangeType::Direct && VirtualRangesOverlap(start, size, range.start, range.size)) return true;
		}
		return false;
	}

	// shortcut: retain 512 changes to cover the observed 262-generation compute gap, revisit if the history runs out again.
	std::array<GpuCodeVmChange, 512> m_gpu_code_vm_changes{};
#endif

	RangeMap              m_ranges;
	Common::Mutex         m_mutex;
	std::atomic<uint64_t> m_memo_checked {0};
	std::atomic<uint64_t> m_memo_missed {0};
};

static void RemoveFreeRange(std::map<uint64_t, uint64_t>& ranges, uint64_t start, uint64_t size) {
	const auto end   = start + size;
	auto       range = ranges.upper_bound(start);
	if (range != ranges.begin()) {
		--range;
	}
	while (range != ranges.end() && range->first < end) {
		const auto range_start = range->first;
		const auto range_end   = range_start + range->second;
		if (range_end <= start) {
			++range;
			continue;
		}
		range = ranges.erase(range);
		if (range_start < start) {
			ranges.emplace(range_start, start - range_start);
		}
		if (end < range_end) {
			ranges.emplace(end, range_end - end);
		}
	}
}

static void AddFreeRange(std::map<uint64_t, uint64_t>& ranges, uint64_t start, uint64_t size) {
	auto end  = start + size;
	auto next = ranges.lower_bound(start);
	if (next != ranges.begin()) {
		auto previous = std::prev(next);
		if (previous->first + previous->second >= start) {
			start = previous->first;
			end   = std::max(end, previous->first + previous->second);
			next  = ranges.erase(previous);
		}
	}
	while (next != ranges.end() && next->first <= end) {
		end  = std::max(end, next->first + next->second);
		next = ranges.erase(next);
	}
	ranges.emplace(start, end - start);
}

// SingleCpuGpuView counters, totals since start (PERF view_index).
struct ViewIndexStats {
	// SingleCpuGpuView: calls past the lock, their tracker pages, views tried whole and the pages they decided.
	std::atomic<uint64_t> views, view_pages, ranges, range_pages;
	// Views left to the page loop, by cause.
	std::atomic<uint64_t> fallback_view, fallback_backing, fallback_unpublished, fallback_alias;
	// Refusals: lock busy, and the check the refused page failed.
	std::atomic<uint64_t> lock_busy, not_direct, no_cpu, multi_alias;
};
static ViewIndexStats g_view_index;
// The caller class of this thread's PhysicalMemory::FindMappings walks.
enum class FindSite : uint8_t { Other, Qualify, View };
static thread_local FindSite t_find_site = FindSite::Other;
struct FindSiteScope {
	explicit FindSiteScope(FindSite site) noexcept: m_saved(std::exchange(t_find_site, site)) {}
	~FindSiteScope() { t_find_site = m_saved; }
	FindSiteScope(const FindSiteScope&)            = delete;
	FindSiteScope& operator=(const FindSiteScope&) = delete;
	FindSite m_saved;
};

#if defined(KYTY_FEX_GUEST)
static void ViewIndexCount(std::atomic<uint64_t>& counter, uint64_t value = 1) {
	counter.fetch_add(value, std::memory_order_relaxed);
}
#endif

class PhysicalMemory {
public:
	enum class AllocationKind { Direct, Pooled, Automatic };
	using PhysicalRanges = std::vector<std::pair<uint64_t, uint64_t>>;

	struct AllocatedBlock {
		uint64_t       start_addr;
		uint64_t       size;
		int            memory_type;
		AllocationKind kind;
	};

	struct Mapping {
		uint64_t start_addr;
		uint64_t size;
#if defined(KYTY_FEX_GUEST)
		// Guard provenance of this exact view. A split or a new view starts without it.
		DirectGuardOwner guard_owner {};
		bool                 guard_cleared = false;
		// Set by a successful RestoreDirectGuard of this exact view (stored 0xf2), consumed by DropGuard.
		bool                 guard_restored = false;
#endif
	};

	PhysicalMemory() {
		EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
		m_free.emplace(0, Size());
	}

	KYTY_CLASS_NO_COPY(PhysicalMemory);

	static uint64_t TotalSize() { return g_guest_memory_size; }
	static uint64_t Size() { return TotalSize() - g_flexible_memory_size; }

	bool Alloc(uint64_t search_start, uint64_t search_end, size_t len, size_t alignment,
	           uint64_t* phys_addr_out, int memory_type,
	           AllocationKind kind = AllocationKind::Direct);
	bool ReserveAutomatic(uint64_t size, PhysicalRanges* ranges);
	void RestoreAutomatic(const PhysicalRanges& ranges);
	bool Available(uint64_t search_start, uint64_t search_end, size_t alignment,
	               uint64_t* phys_addr_out, uint64_t* size_out);
	bool Release(uint64_t start, size_t len);
	bool Map(uint64_t vaddr, uint64_t phys_addr, size_t len);
	bool Unmap(uint64_t vaddr, uint64_t size);
	bool Find(uint64_t phys_addr, PhysicalMemory::AllocatedBlock* out);
	bool CanMapDirect(uint64_t phys_addr, size_t len);
	bool ReleasePoolExpansion(uint64_t phys_addr, size_t len);
	bool GetAllocatedSpan(uint64_t phys_addr, size_t len, bool skip_gaps,
	                      std::vector<AllocatedBlock>* blocks, size_t limit = SIZE_MAX);
	bool GetAllocatedSpan(uint64_t phys_addr, size_t len, std::vector<AllocatedBlock>* blocks, size_t limit = SIZE_MAX) {
		if (blocks==nullptr) return false;
		if (!GetAllocatedSpan(phys_addr,len,false,blocks,limit)) return false;
		if (blocks->size()>limit) { blocks->clear(); return false; }
		return true;
	}
	// With `consistent`, a view not yet published in VirtualRanges yields false instead of exiting.
	std::vector<VirtualRanges::Range> FindMappings(uint64_t phys_addr, size_t len, bool* consistent = nullptr);
	// FindMappings without the X86ModelFindMemo memo: the linear walk.
	std::vector<VirtualRanges::Range> FindMappingsWalk(uint64_t phys_addr, size_t len, bool* consistent);
	// The mapping count, for the PERF line.
	size_t MappingCount() {
		Common::LockGuard lock(m_mutex);
		return m_mappings.size();
	}

	[[nodiscard]] Common::Mutex&                            GetMutex() { return m_mutex; }
	[[nodiscard]] const std::map<uint64_t, AllocatedBlock>& GetPhysicalBlocks() const {
		return m_physical;
	}
	[[nodiscard]] const std::map<uint64_t, Mapping>& GetMappings() const { return m_mappings; }
#if defined(KYTY_FEX_GUEST)
	// Names live in VirtualRanges. Only the owner's clear of an exact guard view is recorded here.
	void RenameUnlocked([[maybe_unused]] uint64_t address, [[maybe_unused]] uint64_t size, const char* /*copy*/,
	                        [[maybe_unused]] DirectGuardOwner clear_owner) noexcept {
#if defined(KYTY_FEX_GUEST)
		for (auto& [vaddr, record]: m_mappings) if (VirtualRangesOverlap(address,size,vaddr,record.size)) {
			record.guard_cleared=clear_owner && record.guard_owner==clear_owner && vaddr==address && record.size==size;
		}
#endif
	}
#endif
#if defined(KYTY_FEX_GUEST)
	bool OwnsDirectGuardBacking(uint64_t physical,uint64_t size) {
		AllocatedBlock allocation{};
		return Find(physical,&allocation) && allocation.kind==AllocationKind::Direct && allocation.memory_type==12 &&
		       physical>=allocation.start_addr && physical-allocation.start_addr<=allocation.size &&
		       size<=allocation.size-(physical-allocation.start_addr);
	}
	// Caller holds the memory operation mutex and has just set protection 0 on exactly this span.
	// Views are not split by protection here, so isolate the exact view as the old per-view record did.
	void MarkGuard(uint64_t address,uint64_t size,DirectGuardOwner owner) noexcept {
		Common::LockGuard lock(m_mutex);
		if (size==0 || UINT64_MAX-address<size) return;
		const auto last=SplitMapping(address+size);
		const auto it=SplitMapping(address);
		if (it!=last && it->first==address && it->second.size==size) it->second.guard_owner=owner;
	}
	// Caller holds the memory operation mutex: the exact view [address,size) at physical was restored by
	// RestoreDirectGuard and its protection has not changed since (DropGuard consumes the witness).
	bool RestoredGuardView(uint64_t address,uint64_t size,uint64_t physical) noexcept {
		Common::LockGuard lock(m_mutex);
		const auto it=m_mappings.find(address);
		return it!=m_mappings.end() && it->second.size==size && it->second.start_addr==physical && it->second.guard_restored;
	}
	// Kind, memory type, protection and name are proven by the caller from m_physical and VirtualRanges.
	Mapping* GuardRecordUnlocked(uint64_t address,uint64_t size,uint64_t physical,DirectGuardOwner owner) noexcept {
		Mapping* match=nullptr;
		for(auto& [vaddr, record]:m_mappings) if(VirtualRangesOverlap(physical,size,record.start_addr,record.size)) {
			if(match || vaddr!=address || record.size!=size || record.start_addr!=physical ||
			   !record.guard_cleared || record.guard_owner!=owner) return nullptr;
			match=&record;
		}
		return match;
	}
	// A protection change splits the views at its bounds and drops their guard provenance, as the
	// old per-view protect did, so catalogue exactness still follows protection boundaries.
	void DropGuard(uint64_t address,uint64_t size) {
		Common::LockGuard lock(m_mutex);
		if (size==0 || UINT64_MAX-address<size) return;
		const auto last=SplitMapping(address+size);
		for (auto it=SplitMapping(address); it!=last; ++it) {
			it->second.guard_owner={};
			it->second.guard_cleared=false;
			it->second.guard_restored=false;
		}
	}
#endif

private:
	void                                  ReclaimAutomatic(uint64_t start, uint64_t size);
	std::map<uint64_t, Mapping>::iterator SplitMapping(uint64_t vaddr);
	std::vector<VirtualRanges::Range> FindMappingsUnlocked(uint64_t phys_addr, size_t len, bool* consistent);
	// KYTY_VIEW_INDEX, under m_mutex: every m_mappings entry added, removed or resized goes through here.
	void IndexView(uint64_t vaddr, const Mapping& mapping, bool add) {
		if (ViewIndexMode() == 0) {
			return;
		}
		auto&           views = m_by_physical[static_cast<size_t>(std::bit_width(mapping.size)) - 1];
		const std::pair view {mapping.start_addr, vaddr};
		if (add) {
			views.insert(view);
		} else {
			views.erase(view);
		}
	}
	std::vector<uint64_t> IndexedViews(uint64_t phys_addr, uint64_t len, uint64_t* visited) const;

	std::map<uint64_t, AllocatedBlock> m_physical;
	std::map<uint64_t, uint64_t>       m_free;
	std::map<uint64_t, uint64_t>       m_automatic_free;
	// Track backing ownership while a transaction changes views before publishing VirtualRanges.
	// Names, protections and memory types live only in VirtualRanges. Physical offsets may alias.
	std::map<uint64_t, Mapping> m_mappings;
	// KYTY_VIEW_INDEX: (physical start, address) of every mapping, by the power of two its size reaches. One window
	// for all sizes would not do: a game can keep a view of several GiB beside thousands of 16 KiB ones.
	std::array<std::set<std::pair<uint64_t, uint64_t>>, 64> m_by_physical;
	Common::Mutex                                           m_mutex;
};

class FlexibleMemory {
public:
	struct Mapping {
		uint64_t vaddr;
		uint64_t size;
		uint64_t backing_offset;
	};

	FlexibleMemory() {
		EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
		m_free.emplace(PhysicalMemory::Size(), Size());
	}

	KYTY_CLASS_NO_COPY(FlexibleMemory);

	static uint64_t Size() { return g_flexible_memory_size; }
	uint64_t        Available();
	void            Charge(uint64_t size);
	void            Release(uint64_t size);

	bool Map(uint64_t vaddr, size_t len, VirtualMemory::Mode mode);
	bool Unmap(uint64_t vaddr, uint64_t size);

	[[nodiscard]] Common::Mutex&                     GetMutex() { return m_mutex; }
	[[nodiscard]] const std::map<uint64_t, Mapping>& GetMappings() const { return m_mappings; }
#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
	uint64_t TestBackingHighWater() const { return m_backing_high_water; }
#endif

private:
	std::map<uint64_t, Mapping>  m_mappings;
	std::map<uint64_t, uint64_t> m_free;
	uint64_t                     m_allocated_total = 0;
	// Only never-issued backing is guaranteed to retain its initial zero contents.
	uint64_t      m_backing_high_water = PhysicalMemory::Size();
	Common::Mutex m_mutex;
};

// All access is serialized by g_memory_operation_mutex.
class PooledMemory {
public:
	struct Mapping {
		uint64_t vaddr;
		uint64_t size;
		uint64_t phys_addr;
	};

	void                   Expand(uint64_t phys_addr, uint64_t size);
	bool                   ReleaseExpansion(uint64_t phys_addr, uint64_t size);
	bool                   Allocate(uint64_t vaddr, uint64_t size, std::vector<Mapping>* mappings);
	bool                   Release(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t Available();
	[[nodiscard]] const std::map<uint64_t, Mapping>& GetMappings() const { return m_mappings; }

private:
	std::map<uint64_t, uint64_t> m_free;
	std::map<uint64_t, Mapping>  m_mappings;
};

static std::unique_ptr<PhysicalMemory>    g_physical_memory;
static std::unique_ptr<FlexibleMemory>    g_flexible_memory;
static std::unique_ptr<PooledMemory>      g_pooled_memory;
static std::unique_ptr<VirtualRanges>     g_virtual_ranges;
static std::unique_ptr<GuestAddressSpace> g_guest_address_space;

// The SRT walker's zero-load test: no byte of the aligned dword lies in a guest virtual range.
static bool UnmappedSrtWalkerLoad(uint64_t address) noexcept {
	VirtualRanges::Range range {};
	return g_virtual_ranges != nullptr && address <= UINT64_MAX - 4 &&
	       (!g_virtual_ranges->Query(address, 1, &range) || range.start >= address + 4);
}
bool IsGuestSrtNullPageWord(uint64_t address) noexcept {
	return g_guest_address_space && g_guest_address_space->IsBiasedNullPageWord(address);
}
static callback_func_t                    g_alloc_callback        = nullptr;
static callback_func_t                    g_free_callback         = nullptr;
static std::atomic<uint64_t>              g_memory_pool_committed = 0;
static void                               MemoryPoolSubtractCommitted(uint64_t len);
// Keep host mappings, physical blocks, placeholders, and virtual ranges in step.
namespace {
// shortcut: 1024 sites and 1024 pairs, never freed; a full table counts in `overflow`. Raise the size if it does.
constexpr size_t OperationSlots=1024;
// A holder's blocked and refused: the contention other threads met while it held the mutex.
struct OperationSite { std::atomic<uint32_t> key{0},via{0}; std::atomic<uint64_t> acquisitions{0},held_ns{0},blocked{0},refused{0}; };
struct OperationPair { std::atomic<uint64_t> key{0}; std::atomic<uint64_t> blocked{0},blocked_ns{0},refused{0}; };
std::array<OperationSite,OperationSlots> g_operation_sites;
std::array<OperationPair,OperationSlots> g_operation_pairs;
std::atomic<uint64_t> g_operation_overflow{0};
// Shared holds, the shared holds that waited, and the outermost exclusive holds that waited or were refused for shared holders.
std::atomic<uint64_t> g_operation_shared{0},g_operation_shared_blocked{0},g_operation_shared_blocked_ns{0};
std::atomic<uint64_t> g_operation_readers_blocked{0},g_operation_readers_blocked_ns{0},g_operation_readers_refused{0};
// Protection queries answered by the per-thread memo, and those that took the shared lock.
std::atomic<uint64_t> g_query_memo_hits{0},g_query_memo_misses{0};
// Wait-word reads answered from the range memo without any lock, or after a new proof under a never-waiting shared try,
// and the locked fallbacks by reason.
enum WaitWordNote { WaitWordFast, WaitWordReproved, WaitWordReplaced, WaitWordRange, WaitWordCopy, WaitWordChanged, WaitWordBusy, WaitWordNotes };
std::array<std::atomic<uint64_t>,WaitWordNotes> g_wait_word{};
// Outermost guard-mode holds, those that escalated, and the nested lock() sites that escalated them.
std::atomic<uint64_t> g_operation_upgrade{0},g_operation_escalated{0};
std::array<OperationSite,OperationSlots> g_operation_escalations;
bool OperationProf() {
	static const bool enabled=[] { const char* value=std::getenv("KYTY_REFRESH_PROF"); return value && std::strtoul(value,nullptr,10)!=0; }();
	return enabled;
}
uintptr_t OperationBase() {
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	static const uintptr_t base=[] { Dl_info info{}; return dladdr(reinterpret_cast<const void*>(&OperationProf),&info) ? reinterpret_cast<uintptr_t>(info.dli_fbase) : uintptr_t(0); }();
	return base;
#else
	return 0;
#endif
}
// The site's offset in the emulator image (atos -o <binary> -l <base> <base+offset>); 0xffffffff outside it.
uint32_t OperationOffset(const void* pc) {
	const auto offset=reinterpret_cast<uintptr_t>(pc)-OperationBase();
	return offset && offset<UINT32_MAX ? uint32_t(offset) : UINT32_MAX;
}
uint64_t OperationNow() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
template <class Slot,class Key> Slot* OperationSlot(std::array<Slot,OperationSlots>& table,Key key) {
	const auto start=size_t((uint64_t(key)*0x9E3779B97F4A7C15ull)>>54);
	for (size_t n=0;n<table.size();++n) {
		auto& slot=table[(start+n)%table.size()];
		auto current=slot.key.load(std::memory_order_relaxed);
		if (current==key || (current==0 && slot.key.compare_exchange_strong(current,key,std::memory_order_relaxed)) || current==key) return &slot;
	}
	g_operation_overflow.fetch_add(1,std::memory_order_relaxed);
	return nullptr;
}
void OperationPairNote(const void* waiter,uint32_t holder,uint64_t blocked_ns,bool refused) {
	if (auto* site=holder ? OperationSlot(g_operation_sites,holder) : nullptr) (refused ? site->refused : site->blocked).fetch_add(1,std::memory_order_relaxed);
	auto* pair=OperationSlot(g_operation_pairs,(uint64_t(OperationOffset(waiter))<<32)|holder);
	if (!pair) return;
	if (refused) { pair->refused.fetch_add(1,std::memory_order_relaxed); return; }
	pair->blocked.fetch_add(1,std::memory_order_relaxed);
	pair->blocked_ns.fetch_add(blocked_ns,std::memory_order_relaxed);
}
} // namespace

// x86_model bit 262144 (per-thread epochs): the readers' side of the memory
// operation mutex as one slot per thread instead of m_readers (libc++ std::shared_mutex: an internal mutex and two condition
// variables, so every lock_shared and unlock_shared writes a cache line all readers share). A reader publishes its slot, then
// reads the writer flag; a writer (under m_mutex, so one at a time) raises the flag, then waits until every other slot is empty.
// Both orders are seq_cst: hardware TSO still lets a store pass a later load (Dekker), so neither side may be relaxed. A reader
// that finds the flag raised empties its slot and polls the flag, never m_mutex (an unescalated guard holds that one and may
// wait for the CP). Same exclusion and writer preference as m_readers, with one difference: a thread's nested shared hold only
// counts (under m_readers it could queue behind a writer that waits for the outer hold: a hang). A writer's try raises the flag
// only once every slot reads empty, so a failed try refuses no reader. Needs bit 32768 and a KYTY_FEX_GUEST build, else X86_MODEL_PREREQ, inert. One instance (g_memory_operation_mutex), so the slots are globals; the mode is read
// once, at the first use, and never changes under a hold.
namespace {
enum class GEpochMode : uint8_t { Off, Slots };
GEpochMode GEpochModeGet() noexcept {
	static const GEpochMode mode = [] {
		const unsigned model = Common::GuestMemory::x86_model;
		if ((model & 262144u) == 0) return GEpochMode::Off;
#if defined(KYTY_FEX_GUEST)
		if ((model & 32768u) == 0) {
			std::fprintf(stderr, "X86_MODEL_PREREQ bit=262144 missing=bit32768\n");
			return GEpochMode::Off;
		}
		std::fprintf(stderr, "X86_MODEL bit=262144 active check=%u slots=128\n", 0u);
		return GEpochMode::Slots;
#else
		std::fprintf(stderr, "X86_MODEL_PREREQ bit=262144 missing=fex_guest\n");
		return GEpochMode::Off;
#endif
	}();
	return mode;
}
[[gnu::always_inline]] inline bool GEpochCounts() noexcept { return GEpochModeGet() != GEpochMode::Off; }
// Guest thread tokens reach 0x46 in a run, plus the host threads that read G: 128 slots, the overflow named once.
constexpr size_t GEpochSlotCount = 128;
struct alignas(128) GEpochSlot { std::atomic<uint32_t> held{0}; };
std::array<GEpochSlot, GEpochSlotCount> g_epoch_slots;
// The holds of the threads past 128 live ones, and of a thread whose slot was returned at its exit (correct, contended).
alignas(128) std::atomic<uint32_t> g_epoch_overflow{0};
alignas(128) std::atomic<bool> g_epoch_writer{false};
std::array<std::atomic<uint64_t>, GEpochSlotCount / 64> g_epoch_free{~uint64_t(0), ~uint64_t(0)};
// Kind of the current m_mutex holder, for the guard counters (read racily by a waiter: diagnostics only). 0 none, 1 exclusive
// (or a guard hold escalated), 2 guard. Written only when the bit is set.
std::atomic<uint8_t> g_epoch_holder_kind{0};
struct GEpochThread {
	int index = -1;     // -1 unassigned, -2 the shared counter
	uint32_t depth = 0; // shared holds of this thread: slots mode, and check mode (nested witness)
	~GEpochThread() {
		if (index >= 0) g_epoch_free[size_t(index) / 64].fetch_or(uint64_t(1) << (index % 64), std::memory_order_release);
		index = -2; // a later thread_local destructor that reads G uses the counter, never a slot handed out again
	}
	std::atomic<uint32_t>& Slot() noexcept {
		if (index == -1) {
			index = -2;
			for (size_t word = 0; word < g_epoch_free.size() && index == -2; ++word) {
				auto free = g_epoch_free[word].load(std::memory_order_relaxed);
				while (free != 0 && !g_epoch_free[word].compare_exchange_weak(free, free & (free - 1), std::memory_order_acquire, std::memory_order_relaxed)) {}
				if (free != 0) index = int(word * 64) + __builtin_ctzll(free);
			}
			if (index == -2) {
				Graphics::PerfStats::Add(Graphics::PerfStats::Counter::X86GOverflow, 1);
				[[maybe_unused]] static const bool named = [] { std::fprintf(stderr, "X86_G_EPOCH_OVERFLOW slots=%zu\n", GEpochSlotCount); return true; }();
			}
		}
		return index >= 0 ? g_epoch_slots[size_t(index)].held : g_epoch_overflow;
	}
};
thread_local GEpochThread t_epoch;
uint64_t GEpochNow() noexcept { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
// CPU pauses, then scheduler yields, then 20 us sleeps: the other side holds G for microseconds, a guard or a VM edit longer.
void GEpochPause(uint32_t round) noexcept {
	if (round < 128) {
#if defined(__aarch64__)
		asm volatile("isb" ::: "memory");
#elif defined(__x86_64__)
		__builtin_ia32_pause();
#endif
	} else if (round < 1024) {
		std::this_thread::yield();
	} else {
		std::this_thread::sleep_for(std::chrono::microseconds(20));
	}
}
void GEpochPublish(std::atomic<uint32_t>& slot, bool counter, bool held) noexcept {
	if (counter) {
		if (held) slot.fetch_add(1, std::memory_order_seq_cst);
		else slot.fetch_sub(1, std::memory_order_seq_cst);
	} else {
		slot.store(held ? 1u : 0u, std::memory_order_seq_cst);
	}
}
// A shared hold in slots mode. wait=false: a try, which never waits.
bool GEpochEnter(bool wait) noexcept {
	using C = Graphics::PerfStats::Counter;
	auto& t = t_epoch;
	if (t.depth != 0) {
		++t.depth;
		Graphics::PerfStats::Add(C::X86GNested, 1);
		return true;
	}
	auto& slot = t.Slot();
	const bool counter = t.index < 0;
	uint64_t start = 0;
	for (uint32_t round = 0;;) {
		GEpochPublish(slot, counter, true);
		if (!g_epoch_writer.load(std::memory_order_seq_cst)) break;
		GEpochPublish(slot, counter, false);
		if (!wait) return false;
		if (start == 0) start = GEpochNow();
		while (g_epoch_writer.load(std::memory_order_relaxed)) GEpochPause(round++);
	}
	t.depth = 1;
	if (start != 0) {
		Graphics::PerfStats::Add(C::X86GSharedSlow, 1);
		Graphics::PerfStats::Add(C::X86GSharedSlowNs, GEpochNow() - start);
	}
	return true;
}
void GEpochLeave() noexcept {
	auto& t = t_epoch;
	if (--t.depth != 0) return;
	GEpochPublish(t.Slot(), t.index < 0, false);
}
// Under m_mutex. True when no thread holds a slot (as m_readers, a writer's own shared hold excludes it too).
bool GEpochEmpty() noexcept {
	for (const auto& slot: g_epoch_slots)
		if (slot.held.load(std::memory_order_seq_cst) != 0) return false;
	return g_epoch_overflow.load(std::memory_order_seq_cst) == 0;
}
// A first scan without the flag, so a failed try refuses no reader; the flag, then the scan that decides.
bool GEpochTryExclude() noexcept {
	if (!GEpochEmpty()) return false;
	g_epoch_writer.store(true, std::memory_order_seq_cst);
	if (GEpochEmpty()) return true;
	g_epoch_writer.store(false, std::memory_order_seq_cst);
	return false;
}
void GEpochNoteDrain(uint64_t ns) noexcept {
	using C = Graphics::PerfStats::Counter;
	Graphics::PerfStats::Add(C::X86GDrains, 1);
	if (ns < 1000) return;
	Graphics::PerfStats::Add(C::X86GDrainWaits, 1);
	Graphics::PerfStats::Add(C::X86GDrainNs, ns);
}
void GEpochExclude() noexcept {
	g_epoch_writer.store(true, std::memory_order_seq_cst);
	if (GEpochEmpty()) {
		GEpochNoteDrain(0);
		return;
	}
	const auto start = GEpochNow();
	for (uint32_t round = 0; !GEpochEmpty();) GEpochPause(round++);
	GEpochNoteDrain(GEpochNow() - start);
}
// The m_readers operations, by mode. Off: m_readers as before (one test more).
bool GReadTry(std::shared_mutex& readers) {
	switch (GEpochModeGet()) {
		case GEpochMode::Slots: return GEpochEnter(false);
		case GEpochMode::Off: break;
	}
	return readers.try_lock_shared();
}
void GReadLock(std::shared_mutex& readers) {
	switch (GEpochModeGet()) {
		case GEpochMode::Slots: (void)GEpochEnter(true); return;
		case GEpochMode::Off: break;
	}
	readers.lock_shared();
}
void GReadUnlock(std::shared_mutex& readers) {
	switch (GEpochModeGet()) {
		case GEpochMode::Slots: GEpochLeave(); return;
		case GEpochMode::Off: break;
	}
	readers.unlock_shared();
}
bool GWriteTry(std::shared_mutex& readers) { return GEpochModeGet() == GEpochMode::Slots ? GEpochTryExclude() : readers.try_lock(); }
void GWriteLock(std::shared_mutex& readers) {
	switch (GEpochModeGet()) {
		case GEpochMode::Slots: GEpochExclude(); return;
		case GEpochMode::Off: break;
	}
	readers.lock();
}
void GWriteUnlock(std::shared_mutex& readers) {
	if (GEpochModeGet() == GEpochMode::Slots) g_epoch_writer.store(false, std::memory_order_seq_cst);
	else readers.unlock();
}
// A guard's blocking acquisition of m_mutex under the bit: counts the guards (check), the blocked ones and those whose holder
// was a guard (the guard against guard pair that MEMOP leaves out of its first ten).
void GEpochGuardLock(std::recursive_mutex& mutex) {
	using C = Graphics::PerfStats::Counter;
	if (mutex.try_lock()) return;
	const bool by_guard = g_epoch_holder_kind.load(std::memory_order_relaxed) == 2;
	const auto start = GEpochNow();
	mutex.lock();
	const auto ns = GEpochNow() - start;
	Graphics::PerfStats::Add(C::X86GGuardBlocked, 1);
	Graphics::PerfStats::Add(C::X86GGuardBlockedNs, ns);
	if (!by_guard) return;
	Graphics::PerfStats::Add(C::X86GGuardByGuard, 1);
	Graphics::PerfStats::Add(C::X86GGuardByGuardNs, ns);
}
void GEpochHolder(uint8_t kind) noexcept {
	if (GEpochCounts()) g_epoch_holder_kind.store(kind, std::memory_order_relaxed);
}
} // namespace

static void NotifyPm4MemoryRelease(bool releases_shared_waiter) noexcept;

// The build keeps frame pointers (-fno-omit-frame-pointer): the caller's caller (`via`) is read from the frame chain.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-address"
void OperationMutex::lock() {
	if (!OperationProf()) [[likely]] { m_mutex.lock(); Exclude(false); return; }
	const void* site=__builtin_return_address(0);
	if (!m_mutex.try_lock()) {
		const auto holder=m_holder.load(std::memory_order_relaxed);
		const auto start=OperationNow();
		m_mutex.lock();
		OperationPairNote(site,holder,OperationNow()-start,false);
	}
	Exclude(true,site,__builtin_return_address(1));
	Acquired(site,__builtin_return_address(1));
}
bool OperationMutex::try_lock() {
	const bool prof=OperationProf();
	if (!m_mutex.try_lock()) {
		if (prof) [[unlikely]] OperationPairNote(__builtin_return_address(0),m_holder.load(std::memory_order_relaxed),0,true);
		return false;
	}
	if (!m_exclusive) {
		if (!GWriteTry(m_readers)) {
			m_mutex.unlock();
			if (prof) [[unlikely]] { g_operation_readers_refused.fetch_add(1,std::memory_order_relaxed); OperationPairNote(__builtin_return_address(0),0,0,true); }
			return false;
		}
		m_escalated=true;
	}
	// Nested in an unescalated guard hold of this thread: escalates like lock(), as the hold succeeded before.
	// The caller frames are walked only for the profile, as in lock(): a frameless caller makes level 1 unreliable.
	if (prof) [[unlikely]] { Exclude(true,__builtin_return_address(0),__builtin_return_address(1)); Acquired(__builtin_return_address(0),__builtin_return_address(1)); }
	else Exclude(false);
	return true;
}
void OperationMutex::lock_upgrade() {
	if (!OperationProf()) [[likely]] {
		if (!GEpochCounts()) [[likely]] m_mutex.lock();
		else GEpochGuardLock(m_mutex);
		if (!m_exclusive++) { m_owner.store(std::this_thread::get_id(),std::memory_order_relaxed); GEpochHolder(2); }
		return;
	}
	const void* site=__builtin_return_address(0);
	if (!m_mutex.try_lock()) {
		const auto holder=m_holder.load(std::memory_order_relaxed);
		const auto start=OperationNow();
		m_mutex.lock();
		OperationPairNote(site,holder,OperationNow()-start,false);
	}
	if (!m_exclusive++) {
		m_owner.store(std::this_thread::get_id(),std::memory_order_relaxed);
		g_operation_upgrade.fetch_add(1,std::memory_order_relaxed);
		GEpochHolder(2);
	}
	Acquired(site,__builtin_return_address(1));
}
bool OperationMutex::try_lock_upgrade() {
	const bool prof=OperationProf();
	if (!m_mutex.try_lock()) {
		if (prof) [[unlikely]] OperationPairNote(__builtin_return_address(0),m_holder.load(std::memory_order_relaxed),0,true);
		return false;
	}
	if (!m_exclusive++) {
		m_owner.store(std::this_thread::get_id(),std::memory_order_relaxed);
		if (prof) [[unlikely]] g_operation_upgrade.fetch_add(1,std::memory_order_relaxed);
		GEpochHolder(2);
	}
	if (prof) [[unlikely]] Acquired(__builtin_return_address(0),__builtin_return_address(1));
	return true;
}
bool OperationMutex::lock_shared() {
	// Only this thread stores its own id, and clears it before its last unlock: a match is its own exclusive hold.
	if (m_owner.load(std::memory_order_relaxed)==std::this_thread::get_id()) return false;
	if (!OperationProf()) [[likely]] { GReadLock(m_readers); return true; }
	const void* site=__builtin_return_address(0);
	if (!GReadTry(m_readers)) {
		const auto holder=m_holder.load(std::memory_order_relaxed);
		const auto start=OperationNow();
		GReadLock(m_readers);
		const auto waited=OperationNow()-start;
		OperationPairNote(site,holder,waited,false);
		g_operation_shared_blocked.fetch_add(1,std::memory_order_relaxed);
		g_operation_shared_blocked_ns.fetch_add(waited,std::memory_order_relaxed);
	}
	g_operation_shared.fetch_add(1,std::memory_order_relaxed);
	if (auto* slot=OperationSlot(g_operation_sites,OperationOffset(site))) {
		slot->acquisitions.fetch_add(1,std::memory_order_relaxed);
		if (!slot->via.load(std::memory_order_relaxed)) slot->via.store(OperationOffset(__builtin_return_address(1)),std::memory_order_relaxed);
	}
	return true;
}
bool OperationMutex::try_lock_shared(OperationTryReadLock& hold) {
	if (m_owner.load(std::memory_order_relaxed)==std::this_thread::get_id()) return true;
	const bool prof=OperationProf();
	if (!GReadTry(m_readers)) {
		if (prof) [[unlikely]] OperationPairNote(__builtin_return_address(0),m_holder.load(std::memory_order_relaxed),0,true);
		return false;
	}
	hold.m_held=true;
	if (!prof) [[likely]] return true;
	hold.m_site=OperationOffset(__builtin_return_address(0));
	hold.m_since=OperationNow();
	g_operation_shared.fetch_add(1,std::memory_order_relaxed);
	if (auto* slot=OperationSlot(g_operation_sites,hold.m_site)) {
		slot->acquisitions.fetch_add(1,std::memory_order_relaxed);
		if (!slot->via.load(std::memory_order_relaxed)) slot->via.store(OperationOffset(__builtin_return_address(1)),std::memory_order_relaxed);
	}
	return true;
}
#pragma clang diagnostic pop
void OperationMutex::unlock_shared() {
	GReadUnlock(m_readers);
	if (Common::GuestMemory::cp_wake_release) NotifyPm4MemoryRelease(false);
}
void OperationMutex::unlock_shared(const OperationTryReadLock& hold) {
	if (hold.m_since) if (auto* slot=OperationSlot(g_operation_sites,hold.m_site)) slot->held_ns.fetch_add(OperationNow()-hold.m_since,std::memory_order_relaxed);
	unlock_shared();
}
// Under m_mutex. The outermost exclusive hold, or the first lock() nested in a guard hold, waits for the shared holders to
// leave and excludes them until the outermost unlock. Readers never take m_mutex, so the wait ends.
void OperationMutex::Exclude(bool prof,const void* site,const void* via) {
	if (!m_escalated) Escalate(prof,site,via);
	if (!m_exclusive++) { m_owner.store(std::this_thread::get_id(),std::memory_order_relaxed); GEpochHolder(1); }
}
// Under m_mutex, owner thread, m_readers not held.
void OperationMutex::Escalate(bool prof,const void* site,const void* via) {
	m_escalating.store(m_exclusive ? 2 : 1,std::memory_order_relaxed);
	if (!prof) GWriteLock(m_readers);
	else if (!GWriteTry(m_readers)) {
		const auto start=OperationNow();
		GWriteLock(m_readers);
		g_operation_readers_blocked.fetch_add(1,std::memory_order_relaxed);
		g_operation_readers_blocked_ns.fetch_add(OperationNow()-start,std::memory_order_relaxed);
	}
	m_escalating.store(0,std::memory_order_relaxed);
	m_escalated=true;
	if (prof && m_exclusive) {
		g_operation_escalated.fetch_add(1,std::memory_order_relaxed);
		if (auto* slot=OperationSlot(g_operation_escalations,OperationOffset(site))) {
			slot->acquisitions.fetch_add(1,std::memory_order_relaxed);
			if (!slot->via.load(std::memory_order_relaxed)) slot->via.store(OperationOffset(via),std::memory_order_relaxed);
		}
	}
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-address"
void OperationMutex::EscalateOwned() {
	if (!UnescalatedOwner()) return;
	if (OperationProf()) [[unlikely]] Escalate(true,__builtin_return_address(0),__builtin_return_address(1));
	else Escalate(false,nullptr,nullptr);
}
#pragma clang diagnostic pop
void OperationMutex::Acquired(const void* site,const void* via) noexcept {
	if (m_depth++) return;
	const auto key=OperationOffset(site);
	m_holder.store(key,std::memory_order_relaxed);
	m_since=OperationNow();
	if (auto* slot=OperationSlot(g_operation_sites,key)) {
		slot->acquisitions.fetch_add(1,std::memory_order_relaxed);
		if (!slot->via.load(std::memory_order_relaxed)) slot->via.store(OperationOffset(via),std::memory_order_relaxed);
	}
}
void OperationMutex::unlock() {
	if (OperationProf() && m_depth && !--m_depth) {
		const auto held=OperationNow()-m_since;
		if (auto* slot=OperationSlot(g_operation_sites,m_holder.exchange(0,std::memory_order_relaxed))) slot->held_ns.fetch_add(held,std::memory_order_relaxed);
	}
	const bool outermost = !--m_exclusive;
	const bool released_readers = outermost && m_escalated;
	if (outermost) {
		m_owner.store(std::thread::id(),std::memory_order_relaxed);
		GEpochHolder(0);
		if (m_escalated) {
			m_escalated=false;
			GWriteUnlock(m_readers);
		}
	}
	m_mutex.unlock();
	if (Common::GuestMemory::cp_wake_release && outermost) NotifyPm4MemoryRelease(released_readers);
}
void ReportOperationMutex(double seconds) {
	if (!OperationProf()) return;
	const auto base=OperationBase();
	const auto name=[&](uint32_t offset) -> const char* {
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
		Dl_info info{};
		if (offset && offset!=UINT32_MAX && dladdr(reinterpret_cast<const void*>(base+offset),&info) && info.dli_sname) return info.dli_sname;
#endif
		return "?";
	};
	struct Site { uint32_t key,via; uint64_t acquisitions,held_ns,blocked,refused; };
	struct Pair { uint64_t key,blocked,blocked_ns,refused; };
	// Static: the caller (RefreshProf::Report) is serialized by its state mutex.
	static std::array<Site,OperationSlots> sites; static std::array<Pair,OperationSlots> pairs;
	size_t site_count=0,pair_count=0;
	uint64_t acquisitions=0,held_ns=0,blocked=0,blocked_ns=0,refused=0;
	for (auto& s: g_operation_sites) if (const auto key=s.key.load(std::memory_order_relaxed)) {
		const Site row{key,s.via.load(std::memory_order_relaxed),s.acquisitions.exchange(0,std::memory_order_relaxed),s.held_ns.exchange(0,std::memory_order_relaxed),
		               s.blocked.exchange(0,std::memory_order_relaxed),s.refused.exchange(0,std::memory_order_relaxed)};
		if (!row.acquisitions && !row.held_ns && !row.blocked && !row.refused) continue;
		acquisitions+=row.acquisitions; held_ns+=row.held_ns; sites[site_count++]=row;
	}
	for (auto& p: g_operation_pairs) if (const auto key=p.key.load(std::memory_order_relaxed)) {
		const Pair row{key,p.blocked.exchange(0,std::memory_order_relaxed),p.blocked_ns.exchange(0,std::memory_order_relaxed),p.refused.exchange(0,std::memory_order_relaxed)};
		if (!row.blocked && !row.refused) continue;
		blocked+=row.blocked; blocked_ns+=row.blocked_ns; refused+=row.refused; pairs[pair_count++]=row;
	}
	std::printf("MEMOP prof %.1fs: acquisitions=%llu held=%.1fms blocked=%llu blocked_wait=%.1fms refused=%llu sites=%zu pairs=%zu overflow=%llu base=0x%llx\n",seconds,
	            (unsigned long long)acquisitions,double(held_ns)/1e6,(unsigned long long)blocked,double(blocked_ns)/1e6,(unsigned long long)refused,site_count,pair_count,
	            (unsigned long long)g_operation_overflow.exchange(0,std::memory_order_relaxed),(unsigned long long)base);
	// Shared holds are counted in acquisitions above and per site, without hold time except the try_lock_shared site
	// (SingleCpuGpuView), whose hold time is in held above; readers_* are exclusive holds that waited
	// for (or a try_lock refused by) shared holders.
	std::printf("MEMOP shared %.1fs: acquisitions=%llu blocked=%llu blocked_wait=%.1fms readers_blocked=%llu readers_wait=%.1fms readers_refused=%llu query_memo_hits=%llu query_memo_misses=%llu\n",seconds,
	            (unsigned long long)g_operation_shared.exchange(0,std::memory_order_relaxed),(unsigned long long)g_operation_shared_blocked.exchange(0,std::memory_order_relaxed),
	            double(g_operation_shared_blocked_ns.exchange(0,std::memory_order_relaxed))/1e6,(unsigned long long)g_operation_readers_blocked.exchange(0,std::memory_order_relaxed),
	            double(g_operation_readers_blocked_ns.exchange(0,std::memory_order_relaxed))/1e6,(unsigned long long)g_operation_readers_refused.exchange(0,std::memory_order_relaxed),
	            (unsigned long long)g_query_memo_hits.exchange(0,std::memory_order_relaxed),(unsigned long long)g_query_memo_misses.exchange(0,std::memory_order_relaxed));
	{
		uint64_t n[WaitWordNotes];
		for (size_t i=0;i<WaitWordNotes;++i) n[i]=g_wait_word[i].exchange(0,std::memory_order_relaxed);
		std::printf("MEMOP waitword %.1fs: fast=%llu reproved=%llu locked_replaced=%llu locked_range=%llu locked_copy=%llu locked_changed=%llu locked_busy=%llu\n",seconds,
		            (unsigned long long)n[WaitWordFast],(unsigned long long)n[WaitWordReproved],(unsigned long long)n[WaitWordReplaced],
		            (unsigned long long)n[WaitWordRange],(unsigned long long)n[WaitWordCopy],(unsigned long long)n[WaitWordChanged],(unsigned long long)n[WaitWordBusy]);
	}
	// Guard-mode holds leave the shared readers running until a nested lock() escalates them (escalate<i>: that lock()).
	static std::array<Site,OperationSlots> escalations;
	size_t escalation_count=0;
	for (auto& s: g_operation_escalations) if (const auto key=s.key.load(std::memory_order_relaxed))
		if (const auto count=s.acquisitions.exchange(0,std::memory_order_relaxed)) escalations[escalation_count++]=Site{key,s.via.load(std::memory_order_relaxed),count,0,0,0};
	std::printf("MEMOP guard %.1fs: upgrade=%llu escalated=%llu\n",seconds,(unsigned long long)g_operation_upgrade.exchange(0,std::memory_order_relaxed),
	            (unsigned long long)g_operation_escalated.exchange(0,std::memory_order_relaxed));
	std::sort(escalations.begin(),escalations.begin()+escalation_count,[](const Site& a,const Site& b) { return a.acquisitions>b.acquisitions; });
	for (size_t i=0;i<std::min<size_t>(escalation_count,5);++i)
		std::printf("MEMOP escalate%zu site=0x%x(%s) via=0x%x(%s) count=%llu\n",i,escalations[i].key,name(escalations[i].key),escalations[i].via,name(escalations[i].via),
		            (unsigned long long)escalations[i].acquisitions);
	// Contended events first (a refused try_lock waits 0 ns), then the wait.
	std::sort(pairs.begin(),pairs.begin()+pair_count,[](const Pair& a,const Pair& b) { return a.blocked+a.refused!=b.blocked+b.refused ? a.blocked+a.refused>b.blocked+b.refused : a.blocked_ns>b.blocked_ns; });
	for (size_t i=0;i<std::min<size_t>(pair_count,10);++i) {
		const auto waiter=uint32_t(pairs[i].key>>32),holder=uint32_t(pairs[i].key);
		std::printf("MEMOP pair%zu waiter=0x%x(%s) holder=0x%x(%s) blocked=%llu blocked_wait=%.2fms refused=%llu\n",i,waiter,name(waiter),holder,name(holder),
		            (unsigned long long)pairs[i].blocked,double(pairs[i].blocked_ns)/1e6,(unsigned long long)pairs[i].refused);
	}
	std::sort(sites.begin(),sites.begin()+site_count,[](const Site& a,const Site& b) { return a.blocked+a.refused!=b.blocked+b.refused ? a.blocked+a.refused>b.blocked+b.refused : a.held_ns>b.held_ns; });
	for (size_t i=0;i<std::min<size_t>(site_count,10);++i)
		std::printf("MEMOP holder%zu site=0x%x(%s) via=0x%x(%s) acquisitions=%llu held=%.2fms blocked=%llu refused=%llu\n",i,sites[i].key,name(sites[i].key),sites[i].via,name(sites[i].via),
		            (unsigned long long)sites[i].acquisitions,double(sites[i].held_ns)/1e6,(unsigned long long)sites[i].blocked,(unsigned long long)sites[i].refused);
	std::fflush(stdout);
}

static OperationMutex g_memory_operation_mutex;
// Every range edit sits in a function that takes the operation mutex, which escalates a guard hold first. An edit by the
// owner of an unescalated guard hold would race the shared readers: stop on it instead.
static void OperationEditWitness() {
	if (g_memory_operation_mutex.UnescalatedOwner()) EXIT("MEMOP_GUARD_UNESCALATED_EDIT\n");
}
// Common::GuestMemory::X86ModelVmRead: the operation mutex hold of a VM reader that edits no
// range. Bit unset: exclusive, as before (inlined, so the MEMOP site stays the caller's). Bit set: shared, so an unescalated guard
// or a CP lease no longer excludes it, and inside this thread's own exclusive or guard hold it takes nothing (no escalation);
// Counts calls and acquisition time
// by class (`calls` then its 3 neighbours, perfStats.h). The callers never hold it shared already: exclusive there would hang.
class VmReadHold final {
public:
	[[gnu::always_inline]] explicit VmReadHold(Graphics::PerfStats::Counter calls) {
		if (!Common::GuestMemory::X86ModelVmRead()) [[likely]] { g_memory_operation_mutex.lock(); m_exclusive=true; return; }
		Acquire(calls);
	}
	~VmReadHold() {
		if (m_exclusive) g_memory_operation_mutex.unlock();
		else if (m_shared) g_memory_operation_mutex.unlock_shared();
	}
	VmReadHold(const VmReadHold&)=delete;
	VmReadHold& operator=(const VmReadHold&)=delete;
private:
	void Acquire(Graphics::PerfStats::Counter calls) {
		using C=Graphics::PerfStats::Counter;
		const auto at=[calls](uint32_t i) { return C(uint32_t(calls)+i); };
		Graphics::PerfStats::Add(calls,1);
		if (calls==C::X86VmQueryCalls && g_memory_operation_mutex.UnescalatedOwner()) Graphics::PerfStats::Add(C::X86VmQueryGuarded,1);
		const auto start=std::chrono::steady_clock::now();
#if defined(KYTY_FEX_GUEST)
		[[maybe_unused]] static const bool witness=[] { std::fprintf(stderr,"X86_MODEL bit=32768 active check=%u\n",0u); return true; }();
		m_shared=g_memory_operation_mutex.lock_shared();
#else
		[[maybe_unused]] static const bool witness=[] { std::fprintf(stderr,"X86_MODEL_PREREQ bit=32768 missing=fex_guest\n"); return true; }();
		g_memory_operation_mutex.lock(); m_exclusive=true;
#endif
		const auto ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count());
		Graphics::PerfStats::Add(at(2),ns);
		if (ns>=1000) Graphics::PerfStats::Add(at(1),1);
	}
	bool m_exclusive=false,m_shared=false;
};
// Keep the renderer alive for the wake without reacquiring the operation mutex.
static std::mutex g_pm4_memory_wake_mutex;
static std::atomic<bool> g_pm4_memory_waiting{false};
// Zero is idle. The top bit marks a ticket with the requested lock modes in its low bits.
// A release replaces that ticket with its monotonic timestamp (or 1 without profiling).
static constexpr uint64_t Pm4ReleaseArmed = uint64_t{1} << 63;
static constexpr uint64_t Pm4ReleaseExclusive = 1, Pm4ReleaseShared = 2;
static std::atomic<uint64_t> g_pm4_release_wait{0};

bool ArmPm4MemoryWake() noexcept {
	g_pm4_memory_waiting.store(true);
	if (!g_memory_operation_mutex.try_lock()) return true;
	g_memory_operation_mutex.unlock();
	DisarmPm4MemoryWake();
	return false;
}

void DisarmPm4MemoryWake() noexcept {
	g_pm4_memory_waiting.store(false);
}

uint64_t ArmPm4ReleaseWake(bool exclusive, bool shared, bool probe) noexcept {
	static uint64_t sequence = 0; // Only the CP arms the wait.
	const uint64_t modes = (exclusive ? Pm4ReleaseExclusive : 0) | (shared ? Pm4ReleaseShared : 0);
	assert(modes && g_pm4_release_wait.load() == 0);
	const uint64_t ticket = Pm4ReleaseArmed | (++sequence << 2) | modes;
	g_pm4_release_wait.store(ticket);
	if (probe && exclusive && g_memory_operation_mutex.try_lock()) {
		g_pm4_release_wait.store(0);
		g_memory_operation_mutex.unlock();
		return 0;
	}
	if (probe && shared) {
		const OperationTryReadLock reader(g_memory_operation_mutex);
		if (reader.owns_lock()) {
			g_pm4_release_wait.store(0);
			return 0;
		}
	}
	return ticket;
}

bool Pm4ReleasePending() noexcept {
	return !(g_pm4_release_wait.load() & Pm4ReleaseArmed);
}

std::chrono::steady_clock::time_point DisarmPm4ReleaseWake() noexcept {
	const auto state = g_pm4_release_wait.exchange(0);
	if (state & Pm4ReleaseArmed) return {};
	const auto ns = std::chrono::nanoseconds(state);
	return std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(ns));
}

static void NotifyPm4MemoryRelease(bool releases_shared_waiter) noexcept {
	// A missed hint is covered by the CP deadline. The CAS below still checks the exact ticket.
	auto ticket = g_pm4_release_wait.load(std::memory_order_relaxed);
	const uint64_t modes = Pm4ReleaseExclusive | (releases_shared_waiter ? Pm4ReleaseShared : 0);
	if (!(ticket & Pm4ReleaseArmed) || !(ticket & modes)) return;
	const auto ns = Graphics::PerfStats::Enabled() ?
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() : 1;
	if (!g_pm4_release_wait.compare_exchange_strong(ticket, uint64_t(ns))) return;
	// A lock above the operation mutex may still be held. Do not wait for the renderer or the CP queue.
	std::unique_lock lock(g_pm4_memory_wake_mutex, std::try_to_lock);
	if (lock.owns_lock() && g_gpu_resources) (void)g_gpu_resources->WakeGuestMemoryWait(true, ticket);
}

#if defined(KYTY_FEX_GUEST)
static void NotifyPm4MemoryUnlock(bool try_only = false) noexcept {
	if (!g_pm4_memory_waiting.exchange(false)) return;
	std::unique_lock lock(g_pm4_memory_wake_mutex, std::try_to_lock);
	if (lock.owns_lock() && g_gpu_resources && g_gpu_resources->WakeGuestMemoryWait(try_only) && Graphics::PerfStats::Enabled()) {
		Graphics::PerfStats::Add(Graphics::PerfStats::Counter::CpMemoryWakeSignals, 1);
	}
}
#endif
// PERF g_holder: the guards exclude each other and every exclusive holder (memory.h), so one tag names the only guard holder of
// G. nullptr: no guard holds it (an exclusive holder, the shared readers, or between two holds).
static std::atomic<const char*> g_guard_tag{nullptr};
static thread_local uint32_t t_guard_depth=0;
struct GHolderSlot { std::atomic<const char*> key{nullptr}; std::atomic<uint64_t> refused{0}; };
static std::array<GHolderSlot,64> g_g_holders;
static std::array<std::atomic<uint64_t>,size_t(CpGSite::Count)> g_g_refused{},g_g_sleeps{},g_g_sleep_ns{};
static std::atomic<uint64_t> g_g_unguarded{0},g_g_overflow{0},g_g_episodes{0};
// The outermost guard of a thread sets the tag after it holds G and clears it before it releases G.
[[maybe_unused]] static void GuardTag(bool enter) noexcept {
	if (!Graphics::PerfStats::Enabled() || (enter ? t_guard_depth++ : --t_guard_depth)) return;
	const char* name = enter && g_hle_import_name ? g_hle_import_name() : nullptr;
	g_guard_tag.store(enter ? (name ? name : "guard_no_import") : nullptr, std::memory_order_relaxed);
}
void NoteCpGRefusal(CpGSite site) noexcept {
	if (!Graphics::PerfStats::Enabled() || !Graphics::GuestGpu::IsGpuThread()) return;
	t_cp_g_site = site;
	g_g_refused[size_t(site)].fetch_add(1, std::memory_order_relaxed);
	const char* tag = g_guard_tag.load(std::memory_order_relaxed);
	if (!tag) { g_g_unguarded.fetch_add(1, std::memory_order_relaxed); return; }
	const size_t start = (reinterpret_cast<uintptr_t>(tag) >> 3) % g_g_holders.size();
	for (size_t n = 0; n < g_g_holders.size(); ++n) {
		auto& slot = g_g_holders[(start + n) % g_g_holders.size()];
		const char* key = nullptr;
		if (slot.key.compare_exchange_strong(key, tag, std::memory_order_relaxed) || key == tag) { slot.refused.fetch_add(1, std::memory_order_relaxed); return; }
	}
	g_g_overflow.fetch_add(1, std::memory_order_relaxed);
}
void NoteCpGSleep(CpGSite site, uint64_t ns, bool new_episode) noexcept {
	g_g_sleeps[size_t(site)].fetch_add(1, std::memory_order_relaxed);
	g_g_sleep_ns[size_t(site)].fetch_add(ns, std::memory_order_relaxed);
	if (new_episode) g_g_episodes.fetch_add(1, std::memory_order_relaxed);
}
void ReportGHandoff(double seconds) {
	static constexpr const char* sites[] = {"none", "lease", "srt_shared", "prefix", "gen_shared", "gen_x", "other"};
	static_assert(std::size(sites) == size_t(CpGSite::Count));
	const auto take = [](std::atomic<uint64_t>& value) { return value.exchange(0, std::memory_order_relaxed); };
	std::array<std::pair<uint64_t, const char*>, std::tuple_size_v<decltype(g_g_holders)>> top{};
	for (size_t i = 0; i < top.size(); ++i) top[i] = {take(g_g_holders[i].refused), g_g_holders[i].key.load(std::memory_order_relaxed)};
	std::partial_sort(top.begin(), top.begin() + 8, top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	char refused[256] = {}, sleeps[256] = {}, holders[1024] = {};
	uint64_t total = 0;
	for (size_t i = 1, r = 0, s = 0; i < std::size(sites); ++i) {
		const auto n = take(g_g_refused[i]), count = take(g_g_sleeps[i]), ns = take(g_g_sleep_ns[i]);
		total += n;
		r += size_t(std::max(0, std::snprintf(refused + r, sizeof(refused) - std::min(r, sizeof(refused)), "%s%s:%llu", i > 1 ? "," : "", sites[i], (unsigned long long)n)));
		s += size_t(std::max(0, std::snprintf(sleeps + s, sizeof(sleeps) - std::min(s, sizeof(sleeps)), "%s%s:%llu/%.2fms", i > 1 ? "," : "", sites[i], (unsigned long long)count, double(ns) / 1e6)));
		r = std::min(r, sizeof(refused)); s = std::min(s, sizeof(sleeps));
	}
	for (size_t i = 0, h = 0; i < 8 && top[i].first && h < sizeof(holders); ++i)
		h += size_t(std::max(0, std::snprintf(holders + h, sizeof(holders) - h, " %s=%llu", top[i].second, (unsigned long long)top[i].first)));
	std::printf("PERF g_holder %.1fs: refused=%llu sites=%s no_guard=%llu overflow=%llu top8%s\n", seconds, (unsigned long long)total, refused,
	            (unsigned long long)take(g_g_unguarded), (unsigned long long)take(g_g_overflow), holders);
	std::printf("PERF g_handoff %.1fs: sleeps=%s episodes=%llu\n", seconds, sleeps, (unsigned long long)take(g_g_episodes));
}
struct DirectPm4LeaseRecord {
	std::weak_ptr<const DirectPm4ReadLease> owner;
	uint64_t address,physical,size;
};
static std::vector<DirectPm4LeaseRecord> g_direct_pm4_leases;
static bool DirectPm4Busy(uint64_t address,uint64_t size,bool physical=false,GpuCodeRefusal* diagnostic=nullptr,const std::shared_ptr<const DirectPm4ReadLease>* context=nullptr,uint64_t exact_physical=0) {
	std::erase_if(g_direct_pm4_leases,[](const auto& entry) { return entry.owner.expired(); });
	context=context && bool(*context) ? context : nullptr;
	if (diagnostic) diagnostic->details[9]=context ? DirectPm4ContextUsable : 0;
	bool busy=false;
	for (const auto& entry:g_direct_pm4_leases) {
		const bool live=!entry.owner.expired();
		if (!live || !VirtualRangesOverlap(address,size,physical ? entry.physical : entry.address,entry.size)) continue;
		if (!diagnostic) return true;
		auto& details=diagnostic->details;
		const bool exact=VirtualRangesOverlap(exact_physical,details[3],entry.physical,entry.size);
		const bool own=context && !entry.owner.owner_before(*context) && !context->owner_before(entry.owner);
		if (!busy) { details[4]=entry.address;details[5]=entry.physical;details[6]=entry.size;if (own) details[9]|=DirectPm4FirstIsOwn; }
		busy=true;
		if (diagnostic->fields) {
			if (details[7]==UINT64_MAX || (exact && details[8]==UINT64_MAX)) { diagnostic->fields=nullptr;diagnostic->literal="INVALID.pm4_overlap_count"; }
			else { ++details[7];details[8]+=uint64_t(exact); }
		}
		if (context) { details[9]|=own ? DirectPm4OwnPage : DirectPm4ForeignPage;if (exact) details[9]|=own ? DirectPm4OwnExact : DirectPm4ForeignExact; }
	}
	return busy;
}
// G held; every decision owner stays alive in the transaction until after G is released.
static DirectCpuStatus DirectPm4PrefixAllowed(const std::shared_ptr<const DirectPm4ReadLease>& root,uint32_t offset,uint64_t physical,uint64_t width,uint64_t storage,uint64_t size,std::span<const uint32_t> packet,bool select_shared_write_data,bool& disjoint_write_data,std::vector<std::shared_ptr<const DirectPm4ReadLease>>& retained,bool committing) {
 const auto refuse=[&](const char* site,DirectCpuStatus status=DirectCpuStatus::CoherenceUnavailable) { return GpuCodeRefuse(site,"physical,width,storage,storage_size,offset,lease_count,none,none,none,none",{physical,width,storage,size,offset,g_direct_pm4_leases.size()},nullptr,nullptr,status); };
 if(!root) return refuse("pm4_prefix.allowed.root_absent");
 if(!root->Commands().data()) return refuse("pm4_prefix.allowed.canonical_absent");
 if(root->Commands().empty()) return refuse("pm4_prefix.allowed.root_empty");
 if(offset>root->Commands().size()) return refuse("pm4_prefix.allowed.offset_bounds");
 if(g_direct_pm4_leases.size()>GpuCodeTableLimit) return refuse("pm4_prefix.allowed.lease_cap");
 // A WRITE_DATA of several dwords, which AcquirePm4Prefix admits only with `block` (no caller passes it), decides as a one-dword
 // WRITE_DATA.
 const auto write_data=DirectPm4WriteDataSize(packet)!=0;
 const auto foreign_page=[&](const DirectPm4LeaseRecord& entry) {
  return GpuCodeRefuse("pm4_prefix.allowed.foreign_page","physical,width,storage,storage_size,offset,foreign_address,foreign_physical,foreign_bytes,none,none",{physical,width,storage,size,offset,entry.address,entry.physical,entry.size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 };
 const DirectPm4LeaseRecord* own=nullptr,*foreign=nullptr;bool overlap=false;
 for(const auto& entry:g_direct_pm4_leases) {
  auto owner=entry.owner.lock();
  if(!owner) continue;
  retained.push_back(std::move(owner));
  const auto& held=retained.back();
  const bool same=!held.owner_before(root) && !root.owner_before(held);
  const bool intersects=VirtualRangesOverlap(storage,size,entry.physical,entry.size);
  if(intersects && !same) {
   foreign=&entry;
   if(((!select_shared_write_data || !write_data)) || VirtualRangesOverlap(physical,width,entry.physical,entry.size))
    return foreign_page(entry);
  }
  overlap|=intersects;
  if(!same) continue;
  if(own) return refuse("pm4_prefix.allowed.own_duplicate");
  if(held.get()!=root.get()) return refuse("pm4_prefix.allowed.own_pointer");
  if(entry.address!=root->GuestAddress()) return refuse("pm4_prefix.allowed.own_address");
  if(entry.size!=root->Commands().size_bytes()) return refuse("pm4_prefix.allowed.own_bytes");
  if(entry.physical>UINT64_MAX-entry.size) return refuse("pm4_prefix.allowed.own_overflow");
  own=&entry;
 }
 if(!own) return refuse("pm4_prefix.allowed.own_absent");
 // No PM4 page conflict: the caller may use the unchanged ordinary scalar path.
 if(!overlap && !committing) return refuse("pm4_prefix.allowed.no_overlap",DirectCpuStatus::UnsupportedDomain);
 // At commit, the retirement in Wait reaps the completed foreign roots that put this label on the prefix path
 // (CommandScheduler::ReapGuestRoots); the conflict ended, the root checks below still apply.
 if(!overlap) {
  static std::atomic<uint32_t> ended{0};
  if(const auto n=ended.fetch_add(1,std::memory_order_relaxed);n<16)
   std::fprintf(stderr,"PM4_PREFIX_OVERLAP_ENDED n=%u physical=%llx width=%llx storage=%llx offset=%x\n",n,(unsigned long long)physical,(unsigned long long)width,(unsigned long long)storage,offset);
 }
 const auto geometry=[&](const char* site) { return GpuCodeRefuse(site,"physical,width,root_physical,root_bytes,offset,storage,storage_size,root_address,none,none",{physical,width,own->physical,own->size,offset,storage,size,own->address},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); };
 const bool disjoint=!VirtualRangesOverlap(physical,width,own->physical,own->size);
 disjoint_write_data=write_data && disjoint;
 if(!disjoint_write_data) {
  if(foreign) return foreign_page(*foreign);
  if(physical<own->physical) return geometry("pm4_prefix.allowed.before_root");
  if(width>own->size) return geometry("pm4_prefix.allowed.width");
  if(physical-own->physical>own->size-width) return geometry("pm4_prefix.allowed.destination_bounds");
  if(physical-own->physical+width>uint64_t(offset)*4) return geometry("pm4_prefix.allowed.unconsumed");
 }
 DirectCpuStatus validation=DirectCpuStatus::CoherenceUnavailable;
 const auto base=g_guest_address_space->GetBackingBase();
 if(!base) return refuse("pm4_prefix.allowed.backing_base",validation);
 if(own->physical>UINT64_MAX-base) return refuse("pm4_prefix.allowed.canonical_overflow",validation);
 if(own->size>UINT64_MAX-(base+own->physical)) return refuse("pm4_prefix.allowed.canonical_end",validation);
 if(reinterpret_cast<uint64_t>(root->Commands().data())!=base+own->physical) return refuse("pm4_prefix.allowed.canonical",validation);
 if(!g_guest_address_space->BackingMatches(own->address,own->size,own->physical,true,&validation)) return refuse("pm4_prefix.allowed.backing_return",validation);
 std::vector<VirtualRanges::Range> ranges;
 if(!g_virtual_ranges->QuerySpan(own->address,own->size,&ranges,GpuCodeAliasLimit)) return refuse("pm4_prefix.allowed.ranges_return");
 for(const auto& range:ranges) if(range.type!=VirtualRangeType::Direct || !(range.protection&(PROT_CPU_READ|PROT_CPU_WRITE)) || (range.protection&PROT_CPU_EXEC) || range.offset!=own->physical+range.start-own->address) return GpuCodeRefuse("pm4_prefix.allowed.root_range","start,size,type,protection,offset,root_address,root_physical,root_bytes,none,none",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset,own->address,own->physical,own->size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 return DirectCpuStatus::Ready;
}
bool IdentityPm4Guard() noexcept {
	return Common::GuestMemory::guest_identity;
}
struct IdentityPm4Span {
	std::weak_ptr<const void> owner;
	uint64_t address,size;
};
// Leaf: nothing is taken under it. Taken under G, E and g_direct_cpu_mutex (unmaps), alone by the CP and the submitters.
static std::mutex g_identity_pm4_mutex;
static std::vector<IdentityPm4Span> g_identity_pm4_spans;
bool IdentityPm4Busy(uint64_t address,uint64_t size,bool quiet) {
	if (!IdentityPm4Guard()) return false;
#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	// Host pages, as DirectPm4Busy and the pending ranges of Begin: a change of a page shared with a live span refuses too.
	// An overflowing range is refused by the authoritative callers before this test; a hint caller gets its own error.
	const long queried=sysconf(_SC_PAGESIZE);
	if (size>UINT64_MAX-address) return false;
	if (queried<=0) return true;
	const uint64_t page=queried,end=address+size,tail=(page-end%page)%page;
	if (tail>UINT64_MAX-end) return false;
	address-=address%page;
	size=end+tail-address;
#endif
	uint64_t live_address=0,live_size=0;
	{
		std::lock_guard lock(g_identity_pm4_mutex);
		for (const auto& span:g_identity_pm4_spans) if (!span.owner.expired() && VirtualRangesOverlap(address,size,span.address,span.size)) { live_address=span.address;live_size=span.size;break; }
	}
	if (!live_size || quiet) return live_size!=0;
	static std::atomic<uint32_t> printed{0};
	if (printed.fetch_add(1,std::memory_order_relaxed)<16)
		std::fprintf(stderr,"IDENTITY_PM4_LIVE address=%llx size=%llx live_address=%llx live_size=%llx\n",(unsigned long long)address,(unsigned long long)size,(unsigned long long)live_address,(unsigned long long)live_size);
	return true;
}
static bool DirectPm4UnmapBusy(uint64_t address, uint64_t size) {
	if (!size || size>UINT64_MAX-address) return true;
	if (DirectPm4Busy(address,size) || IdentityPm4Busy(address,size)) return true;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	for (const auto& entry:g_direct_pm4_leases) if (!entry.owner.expired() && g_guest_address_space->BackingUnmapAffects(address,size,entry.address,entry.size)) return true;
	return false;
#else
	const long queried=sysconf(_SC_PAGESIZE);
	if (queried<=0) return true;
	const uint64_t page=queried,start=address-address%page,end=address+size,tail=(page-end%page)%page;
	return tail>UINT64_MAX-end || DirectPm4Busy(start,end+tail-start);
#endif
}
// The host rights of a guest protection, as the mprotect transaction computes them: none without a CPU or GPU read or write.
static constexpr bool HostReadRemoved(int protection) { return (protection&(PROT_CPU_READ|PROT_CPU_WRITE|PROT_GPU_READ|PROT_GPU_WRITE))==0; }
static bool DirectPm4ProtectionBusy(uint64_t address, uint64_t size, int protection) {
	if (DirectPm4Busy(address,size)) return true;
	if (!(protection&PROT_CPU_EXEC)) return false;
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges->QuerySpan(address,size,&ranges)) return false;
	for (const auto& range:ranges) if (range.type==VirtualRangeType::Direct && DirectPm4Busy(range.offset,range.size,true)) return true;
	return false;
}
struct DirectCpuLiveSpan {
    DirectCpuAccess access;
    uint64_t address, width, physical, storage_physical, storage_size;
};
static const char* DirectPm4RootCpuBlock(uint64_t address,uint64_t size,uint64_t physical,std::optional<DirectCpuLiveSpan>& conflict,bool& transient);
std::shared_ptr<const DirectPm4ReadLease> RetainDirectPm4Root(uint64_t address, uint32_t dwords, bool* busy) {
	if (busy) *busy=false;
	const uint64_t bytes=uint64_t(dwords)*sizeof(uint32_t);
	std::unique_lock operation(g_memory_operation_mutex,std::defer_lock);
	std::optional<DirectCpuLiveSpan> conflict;
	uint64_t physical=0;
	const auto refuse=[&](const char* reason) -> std::shared_ptr<const DirectPm4ReadLease> {
		if (operation.owns_lock()) operation.unlock();
		if (conflict) {
		    std::fprintf(stderr,"DIRECT_PM4_ROOT_REFUSED address=%llx dwords=%u reason=%s physical=%llx access=%u lease_address=%llx lease_width=%llx lease_physical=%llx storage_physical=%llx storage_size=%llx\n",
		                 static_cast<unsigned long long>(address),dwords,reason,static_cast<unsigned long long>(physical),unsigned(conflict->access),
		                 static_cast<unsigned long long>(conflict->address),static_cast<unsigned long long>(conflict->width),static_cast<unsigned long long>(conflict->physical),
		                 static_cast<unsigned long long>(conflict->storage_physical),static_cast<unsigned long long>(conflict->storage_size));
		} else {
		    std::fprintf(stderr,"DIRECT_PM4_ROOT_REFUSED address=%llx dwords=%u reason=%s\n",
		                 static_cast<unsigned long long>(address),dwords,reason);
		}
		return {};
	};
	if (!address || address%4 || !bytes || !Common::GuestMemory::Valid(address,bytes)) return refuse("bounds");
	operation.lock();
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges || !g_physical_memory || !g_guest_address_space || !g_guest_address_space->Owns(address,bytes) || !g_virtual_ranges->QuerySpan(address,bytes,&ranges)) return refuse("virtual_span");
	physical=ranges.front().offset;
	for (const auto& range:ranges) if (range.type!=VirtualRangeType::Direct || !(range.protection&(PROT_CPU_READ|PROT_CPU_WRITE)) || (range.protection&PROT_CPU_EXEC) || range.offset!=physical+range.start-address) return refuse("direct_range");
	bool transient=false;
	if (const auto* block=DirectPm4RootCpuBlock(address,bytes,physical,conflict,transient)) {
		// Same refusal, nothing retained; the caller retries with no lock held and prints its own lines.
		if (busy && transient) { operation.unlock(); *busy=true; return {}; }
		return refuse(block);
	}
	if (!g_guest_address_space->BackingMatches(address,bytes,physical)) return refuse("backing_map");
	std::vector<PhysicalMemory::AllocatedBlock> blocks;
	if (!g_physical_memory->GetAllocatedSpan(physical,bytes,&blocks)) return refuse("physical_span");
	for (const auto& block:blocks) if (block.kind!=PhysicalMemory::AllocationKind::Direct) return refuse("allocation_kind");
	uint64_t covered=0;
	for (const auto& alias:g_physical_memory->FindMappings(physical,bytes)) {
		if ((alias.protection&PROT_CPU_EXEC) || !g_guest_address_space->BackingMatches(alias.start,alias.size,alias.offset)) return refuse("alias");
		if (alias.start==address+alias.offset-physical) covered+=alias.size;
	}
	if (covered!=bytes) return refuse("alias_coverage");
	auto backing=g_guest_address_space->RetainBacking();
	if (!backing) return refuse("backing_owner");
	const auto* commands=reinterpret_cast<const uint32_t*>(g_guest_address_space->GetBackingBase()+physical);
	auto lease=std::shared_ptr<const DirectPm4ReadLease>(new DirectPm4ReadLease(std::move(backing),address,{commands,dwords}));
	std::erase_if(g_direct_pm4_leases,[](const auto& entry) { return entry.owner.expired(); });
	g_direct_pm4_leases.push_back({lease,address,physical,bytes});
	return lease;
}
DirectCpuStatus FindRetainedDirectPm4Root(uint64_t address,std::shared_ptr<const DirectPm4ReadLease>& out) {
	out.reset();
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	if (!operation.owns_lock()) return DirectCpuStatus::RetryMutation;
	for (const auto& entry:g_direct_pm4_leases) {
		if (entry.address==address && (out=entry.owner.lock())) break;
	}
	return DirectCpuStatus::Ready;
}
#include "directCpuAccess.inc.h"
// Registered first, pending checked after: an unmap's Begin checks the registry and adds its pending ranges in one hold of
// g_direct_cpu_mutex, so either it sees this span and refuses, or its pending ranges are seen here until it ends.
std::shared_ptr<const void> RetainIdentityPm4(uint64_t address,uint64_t bytes,DirectCpuStatus* entered) {
	if (entered) *entered=DirectCpuStatus::Ready;
	if (!IdentityPm4Guard() || !bytes || bytes>UINT64_MAX-address) return {};
	auto owner=std::make_shared<const uint64_t>(address);
	{
		std::lock_guard lock(g_identity_pm4_mutex);
		std::erase_if(g_identity_pm4_spans,[](const auto& span) { return span.owner.expired(); });
		g_identity_pm4_spans.push_back({owner,address,bytes});
	}
	if (entered) {
		// The CP takes g_direct_cpu_mutex only by tries, as its other paths: a holder may wait for the G readers (Acquire,
		// "never wait for the tables"). A few tries with CPU pauses, no clock; then the caller suspends or waits for real.
		std::unique_lock lock(g_direct_cpu_mutex,std::defer_lock);
		for (int attempt=0,backoff=16;!lock.try_lock();++attempt,backoff*=2) {
			if (attempt==4) { *entered=DirectCpuStatus::RetryAuthority; return {}; }
			for (int spin=0;spin<backoff;++spin) {
#if defined(__aarch64__)
				asm volatile("isb" ::: "memory");
#elif defined(__x86_64__)
				__builtin_ia32_pause();
#endif
			}
		}
		// A poisoned pending range never ends (CoherenceUnavailable): the caller stops by name, it never reads the span.
		if (const auto status=DirectCpuPending(address,bytes,false); status!=DirectCpuStatus::Ready) { *entered=status; return {}; }
		// No mutation is pending now, but one that ended may have left the span unmapped or unreadable: check the view at each
		// entry, retries included, before anything reads the commands.
		// Never wait for the range table either: busy, the caller suspends and enters again.
		std::vector<VirtualRanges::Range> ranges;
		bool found=false;
		if (!g_virtual_ranges->TryQuerySpanUntil(address,bytes,&ranges,std::chrono::steady_clock::now()+std::chrono::microseconds(50),&found)) {
			*entered=DirectCpuStatus::RetryAuthority;
			return {};
		}
		if (!found || std::any_of(ranges.begin(),ranges.end(),[](const auto& range) { return HostReadRemoved(range.protection); })) {
			*entered=DirectCpuStatus::AccessDenied;
			return {};
		}
	}
	return owner;
}
DirectCpuStatus HoldIdentityPm4(uint64_t address,uint64_t bytes,std::shared_ptr<const void>& out,bool wait) {
	out={};
	if (!IdentityPm4Guard()) return DirectCpuStatus::Ready;
	// The bridge registers a submission's commands, then the native submit of the same thread: one span while it lives. A live
	// owner has stayed registered since its own checked entry, so sharing it needs no new check.
	thread_local std::weak_ptr<const void> last;
	thread_local uint64_t last_address=0,last_bytes=0;
	if (last_address==address && last_bytes==bytes && (out=last.lock())) return DirectCpuStatus::Ready;
	std::optional<std::chrono::steady_clock::time_point> deadline;
	for (;;) {
		auto status=DirectCpuStatus::Ready;
		out=RetainIdentityPm4(address,bytes,&status);
		if (status==DirectCpuStatus::Ready) { last=out;last_address=address;last_bytes=bytes; return status; }
		if (!wait || (status!=DirectCpuStatus::RetryMutation && status!=DirectCpuStatus::RetryAuthority)) return status;
		const auto now=std::chrono::steady_clock::now();
		if (!deadline) deadline=now+GuestStallLimit;
		else if (now>=*deadline) return status;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}
static const char* DirectPm4RootCpuBlock(uint64_t address,uint64_t size,uint64_t physical,std::optional<DirectCpuLiveSpan>& conflict,bool& transient) {
	std::lock_guard lock(g_direct_cpu_mutex);
	// A poisoned pending range (CoherenceUnavailable) never ends: only RetryMutation and a live access are transient.
	if (const auto pending=DirectCpuPending(address,size,false);pending!=DirectCpuStatus::Ready) { transient=pending==DirectCpuStatus::RetryMutation; return "cpu_virtual_pending"; }
	if (const auto pending=DirectCpuPending(physical,size,true);pending!=DirectCpuStatus::Ready) { transient=pending==DirectCpuStatus::RetryMutation; return "cpu_physical_pending"; }
	transient=DirectCpuLive({physical,size,true},&conflict);
	return transient ? "cpu_live" : nullptr;
}


// The base address the PS5 kernel hands out for hint-less user mappings. Guest code can
// assume mappings it did not place explicitly are at or above this (Sony's libc rejects a
// heap below it), so hint-less searches must not fall back to the low system-managed range.
static constexpr uint64_t GUEST_DEFAULT_MAP_BASE = 0x200000000ull;

static uint64_t FindGuestFreeRange(uint64_t search_addr, uint64_t size, uint64_t alignment) {
	auto find_in = [&](uint64_t begin, uint64_t end) {
		auto current = begin;
		while (current < end && size <= end - current) {
			const auto candidate =
			    g_guest_address_space->FindFreeAligned(current, end, size, alignment);
			if (candidate == 0) {
				return uint64_t {0};
			}
			VirtualRanges::Range overlap {};
			if (!g_virtual_ranges->QueryOverlap(candidate, size, &overlap)) {
				return candidate;
			}
			current = overlap.start + overlap.size;
		}
		return uint64_t {0};
	};

	if (search_addr != 0) {
		return find_in(search_addr, HOST_USER_MAX + 1u);
	}
	auto addr = find_in(GUEST_DEFAULT_MAP_BASE, HOST_SYSTEM_MANAGED_MAX + 1u);
	if (addr == 0) {
		addr = find_in(HOST_USER_MIN, HOST_USER_MAX + 1u);
	}
	return addr;
}

// Identity view: a fixed address outside the reserved window (darwin arm64 dyld shared region) cannot be mapped in place.
// Move it into the window and return the new address, which the guest reads back; 0 on failure keeps the named refusal.
static uint64_t RelocateFixedIdentity(uint64_t addr, uint64_t size, uint64_t alignment) {
	if (!Common::GuestMemory::guest_identity || g_guest_address_space->Owns(addr, size)) {
		return addr;
	}
	const auto relocated = FindGuestFreeRange(0, size, alignment);
	std::fprintf(stderr, "GUEST_IDENTITY_RELOCATED from=0x%" PRIx64 " to=0x%" PRIx64 " size=0x%" PRIx64 "\n", addr, relocated, size);
	return relocated != 0 ? relocated : addr;
}

static bool TryWriteBackingTracked(uint64_t vaddr, const void* data, uint64_t size);

bool TryWriteBacking(uint64_t vaddr, const void* data, uint64_t size) {
	if (Graphics::LateRead::Enabled()) [[unlikely]] {
		// Logged before and after: a late-read bind hash racing with the write sees one of them.
		Graphics::LateRead::NoteBackingWrite(vaddr, size);
		const bool written = TryWriteBackingTracked(vaddr, data, size);
		Graphics::LateRead::NoteBackingWrite(vaddr, size);
		return written;
	}
	return TryWriteBackingTracked(vaddr, data, size);
}

static bool TryWriteBackingTracked(uint64_t vaddr, const void* data, uint64_t size) {
	if (!Graphics::GpuCapture::Recording()) [[likely]] {
		const bool written = g_guest_address_space->TryWriteBacking(vaddr, data, size);
		Graphics::NoteGuestStore(vaddr, size); // KYTY_STREAM_REUSE: after the bytes, so no copy keeps the old ones
		return written;
	}
	// Only the GPU side writes the backing directly: a GPU capture does not replay it as an Update.
	Graphics::GpuCapture::GpuWriteSlow(vaddr, size, false);
	const bool written = g_guest_address_space->TryWriteBacking(vaddr, data, size);
	Graphics::NoteGuestStore(vaddr, size);
	Graphics::GpuCapture::GpuWriteSlow(vaddr, size, true);
	return written;
}

bool TryReadBacking(uint64_t vaddr, void* data, uint64_t size) {
	return g_guest_address_space->TryReadBacking(vaddr, data, size);
}

bool IsBacked(uint64_t vaddr, uint64_t size) {
	return g_guest_address_space->IsBacked(vaddr, size);
}

static bool IsCpuAccessible(uint64_t vaddr, uint64_t size, int protection) {
	std::vector<VirtualRanges::Range> ranges;
	return g_virtual_ranges != nullptr && g_virtual_ranges->QuerySpan(vaddr, size, &ranges) &&
	       std::all_of(ranges.begin(), ranges.end(), [protection](const auto& range) {
		       return IsCommittedRangeType(range.type) && (range.protection & protection) != 0;
	       });
}

bool IsCpuReadable(uint64_t vaddr, uint64_t size) {
	// PROT_CPU_WRITE alone also allows loads.
	return IsCpuAccessible(vaddr, size, PROT_CPU_READ | PROT_CPU_WRITE);
}

bool IsCpuWritable(uint64_t vaddr, uint64_t size) {
	return IsCpuAccessible(vaddr, size, PROT_CPU_WRITE);
}

bool TryReadBackingNoWait(uint64_t vaddr, void* data, uint64_t size) {
	return g_guest_address_space && g_guest_address_space->TryReadBacking(vaddr, data, size, /*try_only=*/true);
}

uint64_t BackingHostAddress(uint64_t vaddr, uint64_t size) {
	uint64_t offset = 0;
	if (g_guest_address_space == nullptr || !g_guest_address_space->BackingOffsetOf(vaddr, size, &offset)) {
		return 0;
	}
	return g_guest_address_space->GetBackingBase() + offset;
}

uint64_t BackingAliasBase() {
	return g_guest_address_space != nullptr ? g_guest_address_space->GetBackingBase() : 0;
}

uint64_t BackingAliasSize() {
	return g_guest_address_space != nullptr ? g_guest_address_space->GetBackingSize() : 0;
}

bool TryReadCleanBufferBacking(uint64_t vaddr, void* data, uint64_t size) {
	if (g_gpu_resources != nullptr && IsGpuAddressRange(vaddr, size)) {
		if (!Graphics::GuestGpu::IsGpuThread() ||
		    GetGpuResources().GetBufferCache().HasGpuDirtyBytes(vaddr, size)) {
			return false;
		}
	}
	return TryReadBacking(vaddr, data, size);
}

bool IsGpuDirtyBufferRange(uint64_t vaddr, uint64_t size) {
	return g_gpu_resources != nullptr && Graphics::GuestGpu::IsGpuThread() &&
	       IsGpuAddressRange(vaddr, size) &&
	       GetGpuResources().GetBufferCache().HasGpuDirtyBytes(vaddr, size);
}

bool MaybeGpuModifiedPage(uint64_t vaddr) {
	return g_gpu_resources != nullptr && Graphics::GuestGpu::IsGpuThread() &&
	       IsGpuAddressRange(vaddr, sizeof(uint32_t)) &&
	       GetGpuResources().GetBufferCache().MaybeGpuModifiedPage(vaddr);
}

bool TryReadBufferBacking(uint64_t vaddr, void* data, uint64_t size) {
	if (g_gpu_resources != nullptr && IsGpuAddressRange(vaddr, size)) {
		if (!Graphics::GuestGpu::IsGpuThread()) {
			return false;
		}
		auto& buffers = GetGpuResources().GetBufferCache();
		if (buffers.HasGpuDirtyBytes(vaddr, size, true)) {
			Graphics::CpSplitProf::Drain(Graphics::CpSplitProf::Cause::SyncRead);
			Graphics::CpPipeline::Drain();
			buffers.ReadMemoryWindow(vaddr, size);
		}
		if (!TryReadBacking(vaddr, data, size)) {
			return false;
		}
		buffers.OverlayOwnedWrites(vaddr, data, size);
		return true;
	}
	return TryReadBacking(vaddr, data, size);
}

void ReadGuestMemory(uint64_t vaddr, void* data, uint64_t size) {
	// Unlike upstream, a page that is not GPU-modified still goes through the backing: that read
	// also overlays this fork's GPU-owned writes (OverlayOwnedWrites).
	if (g_gpu_resources == nullptr || !IsGpuAddressRange(vaddr, size) ||
	    !Graphics::GuestGpu::IsGpuThread() ||
	    GetGpuResources().GetTextureCache().WriteBackTick(vaddr, size) != 0 ||
	    !TryReadBufferBacking(vaddr, data, size)) {
		GuardNativeRawRead("read_guest_memory", vaddr, size);
		std::memcpy(data, reinterpret_cast<const void*>(vaddr), size);
	}
}

void GuardNativeRawRead(const char* site, uint64_t vaddr, uint64_t size) {
	// KYTY_FEX_FIXTURE_ALIAS_READ: no memcpy fallback through a guest address, with or without a renderer, valid range or GPU range.
	if (Common::GuestMemory::AliasReadFixture() && size != 0) AliasReadRefuseTerminal(AliasReadRefusal::RawReadGpuDirty, site, vaddr, size);
}

uint64_t ClampRangeSize(uint64_t vaddr, uint64_t size, bool span_holes) {
	const auto clamped_size = TryClampRangeSize(vaddr, size, span_holes);
	if (clamped_size == 0) {
		EXIT("Memory: attempted to access invalid address 0x%016" PRIx64 " with size 0x%016" PRIx64
		     "\n",
		     vaddr, size);
	}
	return clamped_size;
}

uint64_t VirtualRangesGeneration() {
	return g_vma_generation.load(std::memory_order_acquire);
}
uint64_t PhysicalMappingEdits() {
	// With the backing view edits: MapBacking/UnmapBacking change the bytes at an address before the VirtualRanges edit advances
	// g_vma_generation. Both counts only grow, so the sum advances when either does.
	return g_physical_mapping_edits.load(std::memory_order_acquire) + (g_guest_address_space ? g_guest_address_space->BackingMapEdits() : 0);
}

bool IsVirtualAddressKnown(uint64_t vaddr) {
	EXIT_IF(g_virtual_ranges == nullptr);

	return g_virtual_ranges->IsKnown(vaddr);
}

// Opt-in diagnostic (KYTY_MEM_CALLER=1): which guest code asks for big memory, and from where.
static bool MemCallerLog() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_MEM_CALLER");
		return v != nullptr && v[0] != '\0' && v[0] != '0';
	}();
	return enabled;
}

static constexpr uint64_t MEM_CALLER_MIN_SIZE = 256ull << 20u;

static void DescribeGuestCode(uint64_t vaddr, char* out, size_t out_size) {
	auto* p = Common::Singleton<Loader::RuntimeLinker>::Instance()->FindProgramByAddr(vaddr);
	if (p == nullptr) {
		std::snprintf(out, out_size, "-");
		return;
	}
	std::snprintf(out, out_size, "%s+0x%" PRIx64,
	              Common::PathToString(p->file_name.filename()).c_str(), vaddr - p->base_vaddr);
}

// Call before taking g_memory_operation_mutex: FindProgramByAddr takes the linker lock.
static void LogMemCaller(const char* what, uint64_t ret, const void* frame, uint64_t a, uint64_t b,
                         uint64_t c, bool once_per_caller = false) {
	static std::mutex         seen_mutex;
	static std::set<uint64_t> seen_callers;
	if (once_per_caller) {
		std::lock_guard lock(seen_mutex);
		if (!seen_callers.insert(ret).second) {
			return;
		}
	}
	char desc[160];
	DescribeGuestCode(ret, desc, sizeof(desc));
	std::printf("MEMCALL %s tid=%d a=0x%" PRIx64 " b=0x%" PRIx64 " c=0x%" PRIx64 " ret=0x%" PRIx64
	            " %s\n",
	            what, Common::Thread::GetThreadIdUnique(), a, b, c, ret, desc);
	// The guest frames sit just above this HLE entry on the same stack: print the words that are
	// guest code addresses (return addresses; deeper callers come later).
	uint64_t count = once_per_caller ? 128 : 1024;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION mbi {};
	if (VirtualQuery(frame, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
		count = 0;
	} else {
		const auto end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
		count          = std::min<uint64_t>(count, (end - reinterpret_cast<uint64_t>(frame)) / 8);
	}
#endif
	const auto* stack = static_cast<const uint64_t*>(frame);
	for (uint64_t i = 0; i < count; i++) {
		DescribeGuestCode(stack[i], desc, sizeof(desc));
		if (desc[0] != '-') {
			std::printf("MEMCALL   [+0x%03" PRIx64 "] %s\n", i * 8, desc);
		}
	}
	std::fflush(stdout);
}

#define MEM_CALLER(what, size, a, b, c)                                                            \
	do {                                                                                           \
		if (MemCallerLog() && (size) >= MEM_CALLER_MIN_SIZE) {                                     \
			LogMemCaller(what, reinterpret_cast<uint64_t>(__builtin_return_address(0)),            \
			             __builtin_frame_address(0), a, b, c);                                     \
		}                                                                                          \
	} while (0)

#define MEM_CALLER_ONCE(what, a, b, c)                                                             \
	do {                                                                                           \
		if (MemCallerLog()) {                                                                      \
			LogMemCaller(what, reinterpret_cast<uint64_t>(__builtin_return_address(0)),            \
			             __builtin_frame_address(0), a, b, c, true);                               \
		}                                                                                          \
	} while (0)

uint64_t TryClampRangeSize(uint64_t vaddr, uint64_t size, bool span_holes) {
	EXIT_IF(g_virtual_ranges == nullptr);

	const auto clamped_size = g_virtual_ranges->ClampRangeSize(vaddr, size, span_holes);
	if (clamped_size != size && size >= (1ull << 30u) && MemCallerLog()) {
		std::printf("MEMCALL clamp addr=0x%" PRIx64 " size=0x%" PRIx64 " to 0x%" PRIx64 "\n", vaddr,
		            size, clamped_size);
	}
	return clamped_size;
}

void WriteBacking(uint64_t vaddr, const void* data, uint64_t size) noexcept {
	if (!TryWriteBacking(vaddr, data, size)) {
		EXIT("Memory: required direct-backing write failed, addr=0x%016" PRIx64
		     " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
}

void InvalidateMemory(uint64_t vaddr, uint64_t size) {
	if (size == 0 || g_gpu_resources == nullptr) {
		return;
	}
	(void)GetGpuResources().InvalidateMemory(vaddr, size);
}

void PrepareGuestStack(uint64_t vaddr, uint64_t size, const char* owner, bool supplied) {
	if (vaddr == 0 || size == 0) {
		return;
	}
	Graphics::GuestStacks::Register(vaddr, size, owner);
	if (supplied && Graphics::GuestStacks::InvalidateEnabled() && g_gpu_resources != nullptr &&
	    g_gpu_resources->InvalidateMemory(vaddr, size)) {
		Graphics::GuestStacks::NoteInvalidated();
	}
}

void ReleaseGuestStack(uint64_t vaddr) {
	if (vaddr == 0) {
		return;
	}
	// Watches skipped on the stack did not see its CPU writes: hand the range over as written.
	if (const auto unseen = Graphics::GuestStacks::Unregister(vaddr); unseen != 0 && g_gpu_resources != nullptr) {
		(void)g_gpu_resources->InvalidateMemory(vaddr, unseen);
	}
}

void DescribeGpuRange(uint64_t vaddr,uint64_t size,bool* registered,bool* gpu_modified) {
	if (g_gpu_resources) g_gpu_resources->DescribeRange(vaddr,size,registered,gpu_modified);
	else { *registered=false; *gpu_modified=false; }
}
#if defined(KYTY_FEX_GUEST)
bool CpuOnly() { return g_gpu_resources==nullptr; }

// Caller holds g_memory_operation_mutex. [address, address+width) is one Direct view with `rights`, backed only by Direct
// blocks, and neither it nor any alias of its physical bytes has a `forbidden` right.
static bool DirectView(uint64_t address,uint64_t width,int rights,int forbidden) {
	if (!address || !Common::GuestMemory::Valid(address,width) ||
	    !g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return false;
	VirtualRanges::Range view{};
	if (!g_virtual_ranges->Query(address,0,&view) || view.type!=VirtualRangeType::Direct ||
	    (view.protection & rights)!=rights || (view.protection & forbidden) ||
	    width>view.size || address-view.start>view.size-width) return false;
	const uint64_t physical = view.offset + (address - view.start);
	if (!g_guest_address_space->BackingMatches(address,width,physical)) return false;
	std::vector<PhysicalMemory::AllocatedBlock> blocks;
	if (!g_physical_memory->GetAllocatedSpan(physical,width,&blocks) || blocks.empty() ||
	    !std::ranges::all_of(blocks,[](const auto& block) { return block.kind==PhysicalMemory::AllocationKind::Direct; })) return false;
	bool found = false;
	for (const auto& alias : g_physical_memory->FindMappings(physical,width)) {
		if (alias.protection & forbidden) return false;
		found |= alias.start==address && alias.offset==physical && alias.size==width && alias.protection==view.protection;
	}
	return found;
}
bool AgcReferenceClockDirectDestination(uint64_t address) {
	std::lock_guard operation(g_memory_operation_mutex);
	constexpr uint64_t width = sizeof(uint64_t);
	return address % width==0 && DirectView(address,width,PROT_CPU_WRITE | PROT_GPU_WRITE,PROT_CPU_EXEC);
}
int KeysSealed(uint64_t address,uint64_t width) {
	// Never waits: the CP thread calls it between draws.
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	if (!operation.owns_lock()) return -1;
	// The only view: a store noted at another virtual address of the same bytes would miss the memo's range.
	VirtualRanges::Range view{};
	return DirectView(address,width,0,PROT_CPU_WRITE) && g_virtual_ranges->Query(address,0,&view) &&
	       g_physical_memory->FindMappings(view.offset + (address - view.start),width).size()==1 ? 1 : 0;
}
int KeysWriteViews(uint64_t address,uint64_t width) {
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	if (!operation.owns_lock()) return -1;
	VirtualRanges::Range view{};
	if (!g_virtual_ranges || !g_physical_memory || !g_virtual_ranges->Query(address,0,&view)) return 0;
	// Over more than one view: never armable, and another view may be CPU_WRITE.
	if (width>view.size || address<view.start || address-view.start>view.size-width) return 2;
	if (view.type!=VirtualRangeType::Direct) return (view.protection & PROT_CPU_WRITE) ? 2 : 0;
	bool published = false;
	const auto aliases = g_physical_memory->FindMappings(view.offset + (address - view.start),width,&published);
	if (!published) return -1;
	const auto writable = std::ranges::count_if(aliases,[](const auto& alias) { return (alias.protection & PROT_CPU_WRITE)!=0; });
	return writable==0 ? 0 : writable==1 && aliases.size()==1 ? 1 : 2;
}
#if defined(KYTY_FEX_GUEST)
bool ServeCpuWriteWatch(uint64_t address) {
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	const auto page = address - address % page_size;
	// Only a try on the memory operation mutex: the operation in progress may itself wait for the GPU. The view checks may then
	// block on their own locks.
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	if (!operation.owns_lock() || g_gpu_resources==nullptr ||
	    !DirectView(page,page_size,PROT_CPU_READ | PROT_CPU_WRITE | PROT_GPU_READ,PROT_CPU_EXEC | PROT_GPU_WRITE)) return false;
	return g_gpu_resources->TryCpuWriteFault(page);
}
// Caller holds g_memory_operation_mutex. The page's view and its single physical mapping, or false. With `refusal`,
// the counter of the check that failed.
static bool CpuGpuWatchView(uint64_t page,bool write,VirtualRanges::Range& view,std::atomic<uint64_t>** refusal=nullptr) {
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	// CPU-write mappings are also host-readable, as in DecodeMemoryProtection.
	if (!DirectView(page,page_size,write ? PROT_CPU_WRITE : 0,PROT_CPU_EXEC)) {
		if (refusal) *refusal=&g_view_index.not_direct;
		return false;
	}
	if (!g_virtual_ranges->Query(page,0,&view) || !(view.protection & (PROT_CPU_READ | PROT_CPU_WRITE))) {
		if (refusal) *refusal=&g_view_index.no_cpu;
		return false;
	}
	if (g_physical_memory->FindMappings(view.offset + (page - view.start),page_size).size()!=1) {
		if (refusal) *refusal=&g_view_index.multi_alias;
		return false;
	}
	return true;
}
// The page loop over the tracker pages in [first, end).
static bool CpuGpuReadPages(uint64_t first,uint64_t end,std::atomic<uint64_t>** refusal) {
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	VirtualRanges::Range view{};
	for (auto page=first;page<end;page+=page_size) if (!CpuGpuWatchView(page,false,view,refusal)) return false;
	return true;
}
// True only when CpuGpuWatchView(p,false) holds for every tracker page p of [address, address+width),
// which lies inside `view`, the range Query returns for `address`. Valid, BackingMatches and GetAllocatedSpan hold for a
// span exactly when they hold for each of its pages. One published alias equal to the whole span means a single mapping
// covers its physical bytes at this address, so each page's alias list is that page alone. Anything else is undecided.
static bool CpuGpuReadViewWhole(uint64_t address,uint64_t width,const VirtualRanges::Range& view) {
	if (view.type!=VirtualRangeType::Direct || (view.protection & PROT_CPU_EXEC) || !(view.protection & (PROT_CPU_READ | PROT_CPU_WRITE)) ||
	    !address || !Common::GuestMemory::Valid(address,width)) {
		ViewIndexCount(g_view_index.fallback_view);
		return false;
	}
	const uint64_t physical = view.offset + (address - view.start);
	std::vector<PhysicalMemory::AllocatedBlock> blocks;
	if (!g_guest_address_space->BackingMatches(address,width,physical) ||
	    !g_physical_memory->GetAllocatedSpan(physical,width,&blocks) || blocks.empty() ||
	    !std::ranges::all_of(blocks,[](const auto& block) { return block.kind==PhysicalMemory::AllocationKind::Direct; })) {
		ViewIndexCount(g_view_index.fallback_backing);
		return false;
	}
	bool published = false;
	const auto aliases = [&] { FindSiteScope site(FindSite::View); return g_physical_memory->FindMappings(physical,width,&published); }();
	if (!published) {
		ViewIndexCount(g_view_index.fallback_unpublished);
		return false;
	}
	if (aliases.size()!=1 || (aliases[0].protection & PROT_CPU_EXEC) || aliases[0].start!=address || aliases[0].offset!=physical ||
	    aliases[0].size!=width || aliases[0].protection!=view.protection) {
		ViewIndexCount(g_view_index.fallback_alias);
		return false;
	}
	return true;
}
// The page loop's answer from one Query, one backing check, one allocation span and one alias list
// per contiguous view. A view not decided whole runs the page loop on its own pages, in order, so the answer and any
// exit stay the page loop's.
static bool CpuGpuReadViews(uint64_t first,uint64_t end,std::atomic<uint64_t>** refusal) {
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	for (auto page=first;page<end;) {
		VirtualRanges::Range view{};
		// Whole tracker pages from `page` that the loop visits inside the view holding `page`; 0 leaves `page` alone.
		const uint64_t pages = g_virtual_ranges && g_physical_memory && g_guest_address_space && g_virtual_ranges->Query(page,0,&view) ?
		                       std::min((view.size-(page-view.start))/page_size,(end-page-1)/page_size+1) : 0;
		const uint64_t bytes = std::max<uint64_t>(pages,1)*page_size;
		// The page loop's own bound: a last page that extends past `end` is still visited.
		const uint64_t stop = bytes<end-page ? page+bytes : end;
		ViewIndexCount(g_view_index.ranges);
		if (pages==0) ViewIndexCount(g_view_index.fallback_view);
		if (pages!=0 && CpuGpuReadViewWhole(page,bytes,view)) ViewIndexCount(g_view_index.range_pages,pages);
		else if (!CpuGpuReadPages(page,stop,refusal)) return false;
		page=stop;
	}
	return true;
}
// The true single-view verdicts of this thread. The verdict reads VirtualRanges (Query, Protect
// included: g_vma_generation), the PhysicalMemory mappings (FindMappings: g_physical_mapping_edits), the backing views
// (BackingMatches: BackingMapEdits) and the allocations under a view (GetAllocatedSpan), which a release changes only
// after unmapping every view of its bytes (ReleaseDirectMemoryInternal). Each count advances under its own lock before its
// edit, so a verdict taken under the shared operation lock with the three counts unchanged across it stays exact until one
// advances, as the sole view memo (GpuCodeSoleViewImpl) and the protection query memo.
struct SingleViewMemo { uint64_t address=0,size=0; std::array<uint64_t,4> counts{}; };
static thread_local std::array<SingleViewMemo,256> t_single_view_memo{};
std::array<uint64_t,4> SingleViewCounts() {
	return {g_vma_generation.load(std::memory_order_acquire),g_physical_mapping_edits.load(std::memory_order_acquire),
	        g_guest_address_space ? g_guest_address_space->BackingMapEdits() : 0,g_gpu_unmaps.load(std::memory_order_acquire)};
}
bool SingleCpuGpuView(uint64_t address,uint64_t size,bool* busy,bool remember) {
	using Graphics::PerfStats::Counter;
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	if (busy) *busy=false;
	// The product's top byte: aligned targets share their low page and size bits.
	auto* memo = remember && size!=0 && g_guest_address_space ? &t_single_view_memo[((address/page_size)^size*0xc2b2ae3d27d4eb4full)*0x9e3779b97f4a7c15ull>>56] : nullptr;
	const auto counts = memo ? SingleViewCounts() : std::array<uint64_t,4>{};
	const bool remembered = memo && memo->address==address && memo->size==size && memo->counts==counts;
	// A remembered verdict is served without the lock.
	if (remembered) { Graphics::PerfStats::Add(Counter::DirectTargetViewRemembered,1); return true; }
	// On FEX, a failed shared try on the memory operation mutex sets busy if supplied and returns false. The view and backing
	// checks may then block on their own locks. Shared holds coexist with other shared readers and unescalated guards. An
	// exclusive holder or an escalating or escalated guard can exclude them, even without a VM edit.
#if defined(KYTY_FEX_GUEST)
	OperationTryReadLock operation(g_memory_operation_mutex);
#else
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
#endif
	if (!operation.owns_lock()) ViewIndexCount(g_view_index.lock_busy);
	if (busy) *busy=!operation.owns_lock();
	if (!operation.owns_lock() && remembered) Graphics::PerfStats::Add(Counter::DirectTargetViewWould,1);
	if (!operation.owns_lock() || size==0 || address+size<address) return false;
	const auto first = address-address%page_size;
	ViewIndexCount(g_view_index.views);
	ViewIndexCount(g_view_index.view_pages,(address+size-first-1)/page_size+1);
	std::atomic<uint64_t>* refusal = nullptr;
	bool single = false;
	// One decision per contiguous view keeps the shared hold short, and the page loop runs only on a view not decided whole
	// (same answer, CpuGpuReadViewWhole).
	single = CpuGpuReadViews(first,address+size,&refusal);
	if (!single && refusal) ViewIndexCount(*refusal);
	// An edit started since the counts were read (before the lock) leaves no memo and no comparison.
	if (memo) {
		const bool stable = SingleViewCounts()==counts;
		Graphics::PerfStats::Add(remembered && stable ? Counter::DirectTargetViewCompared : Counter::DirectTargetViewComputed,1);
		if (remembered && stable && !single) {
			Graphics::PerfStats::Add(Counter::DirectTargetViewMismatch,1);
			if (static std::atomic<uint32_t> printed{0};printed.fetch_add(1,std::memory_order_relaxed)<16) std::fprintf(stderr,"DIRECT_DRAW_CHECK_MISMATCH kind=target_view address=%llx size=%llx\n",(unsigned long long)address,(unsigned long long)size);
		}
		if (single && stable) *memo={address,size,counts};
	}
	return single;
}
#if defined(KYTY_FEX_GUEST)
#endif
bool PrepareCpuGpuWatch(uint64_t address,bool write,CpuGpuWatch& out,bool* busy) {
	constexpr auto page_size = Graphics::TRACKER_PAGE_SIZE;
	const auto page = address - address % page_size;
	// Only a try on the memory operation mutex: the operation in progress may itself wait for the GPU. The view checks may then
	// block on their own locks.
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	VirtualRanges::Range view{};
	if (busy) *busy=!operation.owns_lock();
	if (!operation.owns_lock() || g_gpu_resources==nullptr || !CpuGpuWatchView(page,write,view)) return false;
	const auto canonical = BackingHostAddress(page,page_size);
	if (!canonical) return false;
	auto retained=g_gpu_resources->RetainGuestImageWriter(page);
	if (!retained) {
		if (const auto owner=g_gpu_resources->GuestComputeOwner()) retained=owner->RetainWriter(page,page_size);
	}
	if (retained && (retained->backing!=g_guest_address_space->RetainBacking() ||
	                 retained->physical+(page-retained->address)!=view.offset+(page-view.start))) return false;
	if (!retained) {
		DirectCpuLease lease;
		t_fault_watch_acquire=true;
		const auto status=AcquireDirectCpu(page,DirectCpuAccess::Read64,lease);
		t_fault_watch_acquire=false;
		// A live lease (capture reservation, scope, label) refuses with CoherenceUnavailable until it is released.
		if (busy) *busy=status==DirectCpuStatus::CoherenceUnavailable || status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority;
		if (status!=DirectCpuStatus::Ready || lease.StorageAddress()!=page ||
		    lease.StorageSize()!=page_size || lease.Aliases().size()!=1) return false;
		retained=std::move(lease.m_record);
	}
	out = CpuGpuWatch{std::move(retained),page,view.start,view.offset,canonical,view.protection,write};
	return true;
}
bool ServeCpuGpuWatch(const CpuGpuWatch& watch) {
	return watch.lease && g_gpu_resources && g_gpu_resources->TryCpuGpuFault(watch.page,watch.write);
}
bool RevalidateCpuGpuWatch(const CpuGpuWatch& watch,bool* busy) {
	std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
	VirtualRanges::Range view{};
	if (busy) *busy=!operation.owns_lock();
	if (!operation.owns_lock() || !watch.lease || !watch.page || !CpuGpuWatchView(watch.page,watch.write,view) ||
	    view.start!=watch.start || view.offset!=watch.offset || view.protection!=watch.protection) return false;
	const auto& retained=*watch.lease;
	constexpr auto page_size=Graphics::TRACKER_PAGE_SIZE;
	const auto displacement=watch.page-retained.storage_address;
	return watch.page>=retained.storage_address && retained.storage_size>=page_size && displacement<=retained.storage_size-page_size &&
	       retained.storage_physical+displacement==view.offset+(watch.page-view.start) &&
	       retained.backing==g_guest_address_space->RetainBacking() && BackingHostAddress(watch.page,page_size)==watch.canonical;
}
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
Graphics::RenderContext* GpuResourcesForTest() noexcept { return g_gpu_resources; }
#endif
bool CpuDestination(uint64_t guest,uint64_t host,uint64_t size) {
	if (!Common::GuestMemory::Valid(guest,size) || host!=Common::GuestMemory::HostAddress(guest,size)) return false;
	FiberMemoryGuard memory;
	if (!CheckGuestWrite(guest,size)) return false;
	if (g_gpu_resources) {
		(void)g_gpu_resources->InvalidateMemory(guest,size);
	}
	return true;
}
#if defined(KYTY_FEX_GUEST)
const char* CpuDestinationUntil(uint64_t guest,uint64_t host,uint64_t size,std::chrono::steady_clock::time_point deadline) {
	if (!Common::GuestMemory::Valid(guest,size) || host!=Common::GuestMemory::HostAddress(guest,size)) return "KERNEL_DIRECTORY_OUTPUT_COPY";
	{
		FiberMemoryGuard memory(deadline,true);
		if (!memory.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
		if (!CheckGuestWrite(guest,size)) return "KERNEL_DIRECTORY_OUTPUT_COPY";
	}
	if (g_gpu_resources && !g_gpu_resources->InvalidateMemoryUntil(guest,size,deadline)) {
		return std::chrono::steady_clock::now()>=deadline ? "BOOT_DLSYM_OUTPUT_GPU_TIMEOUT" : "BOOT_DLSYM_OUTPUT_GPU_REFUSED";
	}
	return std::chrono::steady_clock::now()>=deadline ? "BOOT_DLSYM_PUBLISH_TIMEOUT" : nullptr;
}
#endif
#endif
void InstallGpuResources(Graphics::RenderContext* resources) noexcept {
 std::lock_guard domain(g_program_gpu_domain);
 std::lock_guard operation(g_memory_operation_mutex);
	EXIT_IF(resources != nullptr && g_gpu_resources != nullptr);
 // Deferred renderer startup must retain mappings committed before MapGpuRange had a renderer.
 if(resources && g_virtual_ranges) for(const auto& range:g_virtual_ranges->SnapshotGuest()) {
  if(IsCommittedRangeType(range.type) && range.type!=VirtualRangeType::JsonProjection && !range.gpu_excluded &&
     IsGpuAddressRange(range.start,range.size)) resources->MapMemory(range.start,range.size);
 }
	std::lock_guard wake_lock(g_pm4_memory_wake_mutex);
	g_gpu_resources = resources;
}

bool HandleGpuFault(Graphics::PageFaultAccess access, uint64_t guest_vaddr,
                    [[maybe_unused]] uint64_t guest_pc) noexcept {
	// Execute and Unknown accesses are rejected by RenderContext::HandleFault.
	return g_gpu_resources != nullptr && g_gpu_resources->HandleFault(access, guest_vaddr);
}

bool DescribeNearestGpuMapping(uint64_t fault_vaddr, uint64_t* begin, uint64_t* end) noexcept {
	return g_gpu_resources != nullptr && g_gpu_resources->DescribeNearestMapping(fault_vaddr, begin, end);
}

Graphics::GuestGpuScopeRetry GpuScopeFault(uint64_t guest_vaddr, Graphics::PageFaultAccess access) noexcept {
	return g_gpu_resources ? g_gpu_resources->GpuScopeFault(guest_vaddr, access) : Graphics::GuestGpuScopeRetry{};
}

struct PrtAperture {
	uint64_t address = 0;
	uint64_t size    = 0;
};

constexpr int      PRT_APERTURE_MAX_INDEX = 2;
constexpr uint64_t PRT_PAGE_SIZE          = 0x4000;
constexpr uint64_t PRT_APERTURE_START     = 0x0f00000000ull;
constexpr uint64_t PRT_APERTURE_END       = 0xfc00000000ull;

static std::array<PrtAperture, PRT_APERTURE_MAX_INDEX + 1> g_prt_apertures {};
static Common::Mutex                                       g_prt_aperture_mutex;

bool TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size) {
	return g_guest_address_space->CopySparseMemory<false>(vaddr, data, size);
}

bool CopySparseMemory(uint64_t vaddr, void* data, uint64_t size, [[maybe_unused]] bool* refused) {
#if defined(KYTY_FEX_GUEST)
	// guest_identity: no fault under the address-space locks; a watched page is served here with them released (and
	// never on the CP back or recorder thread), then the whole copy runs again. 4 services at most per unreadable address: the
	// count restarts only when the first unreadable address moves forward, so the loop ends.
	if (Common::GuestMemory::guest_identity) {
		uint64_t last = 0;
		for (unsigned services = 0;;) {
			uint64_t unreadable = 0;
			if (g_guest_address_space->CopySparseMemory<true>(vaddr, data, size, &unreadable)) {
				return true;
			}
			if (unreadable > last) {
				last     = unreadable;
				services = 0;
			}
			if (unreadable == 0) {
				return false;
			}
			if (const char* refusal = services == 4 ? "services" : Loader::FexGuest::ServeIdentityGpuPage(unreadable, false)) {
				std::printf("IDENTITY_SPARSE_COPY_REFUSED address=0x%016" PRIx64 " range=0x%016" PRIx64 "+0x%" PRIx64 " services=%u reason=%s\n", unreadable, vaddr, size, services, refusal);
				if (refused != nullptr) {
					*refused = true;
				}
				return false;
			}
			services++;
		}
	}
#endif
	return g_guest_address_space->CopySparseMemory<true>(vaddr, data, size);
}

AliasRead AliasReadable(uint64_t vaddr, uint64_t size, uint64_t page) {
	if (size == 0 || page == 0 || size > UINT64_MAX - vaddr) {
		return AliasRead::Mixed;
	}
	const auto end  = vaddr + size;
	const auto tail = end % page;
	if (tail != 0 && page - tail > UINT64_MAX - end) {
		return AliasRead::Mixed;
	}
	const auto first = vaddr - vaddr % page;
	const auto last  = tail != 0 ? end + (page - tail) : end;
	return g_guest_address_space != nullptr ? g_guest_address_space->AliasReadable(first, last - first) : AliasRead::Mixed;
}

// KYTY_FEX_FIXTURE_ALIAS_READ, indexed by AliasReadRefusal.
static std::atomic<uint64_t> g_alias_read_refusals[7] {};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

uint64_t AliasReadRefusalCount(AliasReadRefusal cause) noexcept {
	return g_alias_read_refusals[static_cast<size_t>(cause)].load(std::memory_order_relaxed);
}

void PrintAliasReadCounters() {
	const auto n = [](AliasReadRefusal cause) { return static_cast<unsigned long long>(g_alias_read_refusals[static_cast<size_t>(cause)].load(std::memory_order_relaxed)); };
	std::printf("ALIAS_READ_COUNTERS alias_refuse=private:%llu,mixed:%llu,lost:%llu seed_gpu_dirty=%llu raw_read_gpu_dirty=%llu replay_stuck=%llu publish_lost=%llu\n", n(AliasReadRefusal::Private), n(AliasReadRefusal::Mixed), n(AliasReadRefusal::Lost), n(AliasReadRefusal::SeedGpuDirty), n(AliasReadRefusal::RawReadGpuDirty), n(AliasReadRefusal::ReplayStuck), n(AliasReadRefusal::PublishLost));
	std::fflush(stdout);
}

void AliasReadRefuseTerminal(AliasReadRefusal cause, const char* site, uint64_t vaddr, uint64_t size) {
	static constexpr const char* names[7] = {"alias_private", "alias_mixed", "alias_admission_lost", "seed_gpu_dirty", "raw_read_gpu_dirty", "replay_stuck", "publish_lost"};
	const auto index = static_cast<size_t>(cause);
	g_alias_read_refusals[index].fetch_add(1, std::memory_order_relaxed);
	std::printf("PERF arm_native refuse=%s site=%s address=%016" PRIx64 " size=%016" PRIx64 "\n", names[index], site, vaddr, size);
	PrintAliasReadCounters();
	EXIT("ALIAS_READ refuse=%s site=%s address=%016" PRIx64 " size=%016" PRIx64 "\n", names[index], site, vaddr, size);
}

void AdmitAliasPages(const char* site, uint64_t vaddr, uint64_t size, uint64_t page) {
	const auto admission = AliasReadable(vaddr, size, page);
	if (admission != AliasRead::Readable) {
		AliasReadRefuseTerminal(admission == AliasRead::Private ? AliasReadRefusal::Private : AliasReadRefusal::Mixed, site, vaddr, size);
	}
}

void ReadThroughAlias(const char* site, uint64_t vaddr, void* data, uint64_t size) {
	if (!TryReadSparseBacking(vaddr, data, size)) {
		AliasReadRefuseTerminal(AliasReadRefusal::Lost, site, vaddr, size);
	}
}

void CopyThroughAlias(const char* site, uint64_t vaddr, void* data, uint64_t size) {
	AdmitAliasPages(site, vaddr, size, 1);
	ReadThroughAlias(site, vaddr, data, size);
}

SparseCopyStats GetSparseCopyStats() {
	return g_guest_address_space != nullptr ? g_guest_address_space->GetSparseCopyStats() : SparseCopyStats {};
}

void ReportSparseCopyCache() {
	const auto s = GetSparseCopyStats();
	if (s.mode == 0) {
		return;
	}
	// Totals since start, so the last line covers the whole session.
	std::printf("PERF sparsecopy total: mode=%d checked=%" PRIu64 " locked=%" PRIu64 " stale_bytes=%" PRIu64
	            " stale_maps=%" PRIu64 " bumps_maps=%" PRIu64 " bumps_bytes=%" PRIu64 "\n",
	            s.mode, s.checked, s.locked, s.stale_bytes, s.stale_maps, s.map_bumps, s.byte_bumps);
}

void ReportViewIndex() {
	const size_t mappings = g_physical_memory != nullptr ? g_physical_memory->MappingCount() : 0;
	const auto& s = g_view_index;
	const auto  n = [](const std::atomic<uint64_t>& value) { return value.load(std::memory_order_relaxed); };
	// Totals since start, so the last line covers the whole session.
	std::printf("PERF view_index total: mode=%d mappings=%zu largest=0x%" PRIx64 " find_calls=%" PRIu64 " scanned=%" PRIu64
	            " visited=%" PRIu64 " find_ns=%" PRIu64 " verify_checked=%" PRIu64 " verify_diffs=%" PRIu64
	            " verify_raced=%" PRIu64 " views=%" PRIu64 " view_pages=%" PRIu64 " ranges=%" PRIu64
	            " range_pages=%" PRIu64 " fallback_view=%" PRIu64 " fallback_backing=%" PRIu64
	            " fallback_unpublished=%" PRIu64 " fallback_alias=%" PRIu64 " lock_busy=%" PRIu64
	            " not_direct=%" PRIu64 " no_cpu=%" PRIu64 " multi_alias=%" PRIu64 " retries=%" PRIu64
	            " retry_same_generation=%" PRIu64 "\n",
	            ViewIndexMode(), mappings, uint64_t {0}, n(g_view_search.calls), uint64_t {0}, n(g_view_search.visited),
	            n(g_view_search.ns), n(g_view_search.checked), uint64_t {0}, uint64_t {0}, n(s.views), n(s.view_pages), n(s.ranges),
	            n(s.range_pages), n(s.fallback_view), n(s.fallback_backing), n(s.fallback_unpublished),
	            n(s.fallback_alias), n(s.lock_busy), n(s.not_direct), n(s.no_cpu), n(s.multi_alias), uint64_t {0},
	            uint64_t {0});
}

static bool SelfTestSub64SharedPlaceholderAlias() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	constexpr uint64_t PageSize    = 0x4000;
	const auto         granularity = g_guest_address_space->GetGranularity();
	if (granularity < PageSize * 2u) {
		LOGF_COLOR(
		    Log::Color::Yellow,
		    "\t direct-memory sub-64K placeholder self-test skipped: granularity too small\n");
		return true;
	}

	const auto base = FindGuestFreeRange(0, granularity, granularity);
	if (base == 0) {
		LOGF_COLOR(Log::Color::Red,
		           "\t direct-memory sub-64K placeholder self-test: reserve unavailable\n");
		return false;
	}

	const auto alias          = base + PageSize;
	bool       ok             = false;
	auto       failure_reason = GuestBackingStore::FailureReason::None;
	if (g_guest_address_space->MapBacking(alias, PageSize, PageSize, VirtualMemory::Mode::ReadWrite,
	                                      &failure_reason)) {
		auto* ptr = Common::GuestMemory::Pointer<uint64_t>(alias,PageSize);
		*ptr      = 0x4b59545953553634ull; // "KYTYSU64"
		ok        = (*ptr == 0x4b59545953553634ull);
		std::memset(ptr, 0, PageSize);

		ok = g_guest_address_space->UnmapBacking(alias, PageSize) && ok;
	}

	LOGF_COLOR(
	    ok ? Log::Color::Green : Log::Color::Red,
	    "\t direct-memory sub-64K placeholder self-test: %s%s%s\n", ok ? "ok" : "failed",
	    ok ? "" : ", reason = ", ok ? "" : GuestBackingStore::GetFailureReasonName(failure_reason));
	return ok;
#else
	return true;
#endif
}

static int ReplaceFixedRangeWithReserved(uint64_t start, uint64_t size,
                                        VirtualRangeType type = VirtualRangeType::Reserved);

void Initialize() {
	std::lock_guard operation(g_memory_operation_mutex);
	{ std::lock_guard direct(g_direct_cpu_mutex); EXIT_IF(!g_direct_cpu_accesses.empty() || !g_direct_pm4_leases.empty() || !g_direct_cpu_pending.empty()); g_direct_cpu_open=true; }
	const auto params = Loader::SystemContentGetMemoryParams();
	if (params.flexible_size != 0) {
		g_flexible_memory_size = params.flexible_size;
	}
	g_cpu_table_memory = std::max(params.cpu_table_memory, INCLUDED_TABLE_MEMORY);
	g_gpu_table_memory = std::max(params.gpu_table_memory, INCLUDED_TABLE_MEMORY);

	const auto table_overhead = g_cpu_table_memory + g_gpu_table_memory +
	                            std::max(params.amm_table_memory, INCLUDED_TABLE_MEMORY) -
	                            3 * INCLUDED_TABLE_MEMORY;
	const auto memory_budget = GUEST_MEMORY_BUDGET +
	                           (Loader::SystemContentIsTrinityMode() ? 1216ull * 1024ull * 1024ull : 0);
	EXIT_IF(g_flexible_memory_size + table_overhead >= memory_budget - RESERVED_CACHE_SIZE);
	g_guest_memory_size = memory_budget - RESERVED_CACHE_SIZE - table_overhead;
	LOGF("\t flexible memory size = %" PRIu64 " MiB, direct memory size = %" PRIu64 " MiB\n",
	     g_flexible_memory_size / (1024ull * 1024ull),
	     (g_guest_memory_size - g_flexible_memory_size) / (1024ull * 1024ull));

	g_guest_address_space = std::make_unique<GuestAddressSpace>(PhysicalMemory::TotalSize());
	g_physical_memory     = std::make_unique<PhysicalMemory>();
	g_flexible_memory     = std::make_unique<FlexibleMemory>();
	g_pooled_memory       = std::make_unique<PooledMemory>();
	g_virtual_ranges      = std::make_unique<VirtualRanges>();
	Graphics::ShaderRecompiler::IR::SetUnmappedLoadProbe(&UnmappedSrtWalkerLoad);
	EXIT_IF(!g_guest_address_space->SelfTest());
	EXIT_IF(!SelfTestSub64SharedPlaceholderAlias());
	if (Graphics::MemTrackProf::Enabled()) {
		using Graphics::MemTrackProf::Mapping;
		Graphics::MemTrackProf::SetClassifier([](uint64_t vaddr) {
			const int kind = g_guest_address_space != nullptr ? g_guest_address_space->MappingKindOf(vaddr) : 2;
			return kind == 0 ? Mapping::Backing : kind == 1 ? Mapping::Private : Mapping::Unknown;
		});
		Graphics::MemTrackProf::SetMapStats([] {
			Graphics::MemTrackProf::MapStats stats;
			if (g_guest_address_space != nullptr) {
				g_guest_address_space->MapStats(&stats.backing_bytes, &stats.backing_views, &stats.aliased_bytes,
				                                &stats.private_bytes);
			}
			return stats;
		});
	}
}

void Shutdown() {
	Graphics::MemTrackProf::SetClassifier(nullptr);
	Graphics::MemTrackProf::SetMapStats(nullptr);
	std::lock_guard operation(g_memory_operation_mutex);
	std::lock_guard direct(g_direct_cpu_mutex);
	g_direct_cpu_open=false;
	std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
	std::erase_if(g_direct_pm4_leases,[](const auto& entry) { return entry.owner.expired(); });
	// Do not destroy the arena while any borrowed commands, aliases or poisoned mutation survive.
	EXIT_IF(!g_direct_cpu_accesses.empty() || !g_direct_pm4_leases.empty() || !g_direct_cpu_pending.empty() || (g_guest_address_space && !g_guest_address_space->BackingExclusivelyOwned()));
	Graphics::ShaderRecompiler::IR::SetUnmappedLoadProbe(nullptr);
	g_pooled_memory.reset();
	g_flexible_memory.reset();
	g_physical_memory.reset();
	g_virtual_ranges.reset();
	g_guest_address_space.reset();
}

struct AlignedPos {
	uint64_t value = 0;
	bool     valid = false;
};

static constexpr AlignedPos GetAlignedPos(uint64_t pos, size_t alignment) {
	if (alignment == 0) {
		return {pos, true};
	}

	const auto remainder = pos % alignment;
	const auto increment = (remainder != 0 ? alignment - remainder : 0);
	if (increment > UINT64_MAX - pos) {
		return {};
	}

	return {pos + increment, true};
}

static_assert(!GetAlignedPos(UINT64_MAX - 1, 4).valid);

void RegisterCallbacks(callback_func_t alloc_func, callback_func_t free_func) {
	EXIT_IF(g_alloc_callback != nullptr || g_free_callback != nullptr);
	EXIT_IF(alloc_func == nullptr || free_func == nullptr);

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	g_alloc_callback = alloc_func;
	g_free_callback  = free_func;

	g_physical_memory->GetMutex().Lock();
	for (const auto& [vaddr, mapping]: g_physical_memory->GetMappings()) {
		g_alloc_callback(vaddr, mapping.size);
	}
	g_physical_memory->GetMutex().Unlock();

	g_flexible_memory->GetMutex().Lock();
	for (const auto& [_, block]: g_flexible_memory->GetMappings()) {
		g_alloc_callback(block.vaddr, block.size);
	}
	g_flexible_memory->GetMutex().Unlock();

	for (const auto& [_, mapping]: g_pooled_memory->GetMappings()) {
		g_alloc_callback(mapping.vaddr, mapping.size);
	}
}

bool PhysicalMemory::Alloc(uint64_t search_start, uint64_t search_end, size_t len, size_t alignment,
                           uint64_t* phys_addr_out, int memory_type, AllocationKind kind) {
	if (phys_addr_out == nullptr) {
		return false;
	}

	Common::LockGuard lock(m_mutex);

	search_end = std::min<uint64_t>(search_end, Size());
	if (search_start >= search_end) {
		return false;
	}

	auto range = m_free.upper_bound(search_start);
	if (range != m_free.begin()) {
		range--;
	}
	for (; range != m_free.end() && range->first < search_end; ++range) {
		const auto range_end   = std::min<uint64_t>(range->first + range->second, search_end);
		const auto lower_bound = std::max(range->first, search_start);
		const auto aligned     = GetAlignedPos(lower_bound, alignment);
		const auto free_pos    = aligned.value;
		if (!aligned.valid || free_pos < lower_bound || free_pos > range_end ||
		    len > range_end - free_pos) {
			continue;
		}

		AllocatedBlock b {};
		b.size           = len;
		b.start_addr     = free_pos;
		b.memory_type    = memory_type;
		b.kind           = kind;

		RemoveFreeRange(m_free, free_pos, len);
		EXIT_IF(!m_physical.emplace(b.start_addr, b).second);
		if (kind == AllocationKind::Automatic) {
			AddFreeRange(m_automatic_free, free_pos, len);
		}

		*phys_addr_out = free_pos;
		return true;
	}

	return false;
}

bool PhysicalMemory::Available(uint64_t search_start, uint64_t search_end, size_t alignment,
                               uint64_t* phys_addr_out, uint64_t* size_out) {
	if (phys_addr_out == nullptr || size_out == nullptr) {
		return false;
	}

	Common::LockGuard lock(m_mutex);

	search_end = std::min<uint64_t>(search_end, Size());
	if (search_start >= search_end) {
		return false;
	}

	uint64_t best_addr = 0;
	uint64_t best_size = 0;

	auto range = m_free.upper_bound(search_start);
	if (range != m_free.begin()) --range;
	for (; range != m_free.end(); ++range) {
		const auto [range_start, range_size] = *range;
		if (range_start >= search_end) {
			break;
		}
		const auto range_end   = std::min<uint64_t>(range_start + range_size, search_end);
		const auto lower_bound = std::max(range_start, search_start);
		const auto aligned     = GetAlignedPos(lower_bound, alignment);
		const auto free_pos    = aligned.value;
		if (aligned.valid && free_pos >= lower_bound && free_pos < range_end &&
		    range_end - free_pos > best_size) {
			best_addr = free_pos;
			best_size = range_end - free_pos;
		}
	}

	if (best_size == 0) {
		return false;
	}

	*phys_addr_out = best_addr;
	*size_out      = best_size;
	return true;
}

bool PhysicalMemory::ReserveAutomatic(uint64_t size, PhysicalRanges* ranges) {
	Common::LockGuard lock(m_mutex);
	for (const auto& [start, available]: m_automatic_free) {
		const auto length = std::min(size, available);
		ranges->emplace_back(start, length);
		size -= length;
		if (size == 0) {
			for (const auto& [offset, length]: *ranges) {
				RemoveFreeRange(m_automatic_free, offset, length);
			}
			return true;
		}
	}
	ranges->clear();
	return false;
}

void PhysicalMemory::RestoreAutomatic(const PhysicalRanges& ranges) {
	Common::LockGuard lock(m_mutex);
	for (const auto& [start, size]: ranges) {
		AddFreeRange(m_automatic_free, start, size);
	}
}

void PhysicalMemory::ReclaimAutomatic(uint64_t start, uint64_t size) {
	const auto end   = start + size;
	auto       owner = m_physical.upper_bound(start);
	if (owner != m_physical.begin()) {
		--owner;
	}
	bool automatic = false;
	for (; owner != m_physical.end() && owner->first < end; ++owner) {
		const auto& block = owner->second;
		if (block.kind != AllocationKind::Automatic || block.start_addr + block.size <= start) {
			continue;
		}
		const auto first = std::max(start, block.start_addr);
		const auto last  = std::min(end, block.start_addr + block.size);
		AddFreeRange(m_automatic_free, first, last - first);
		automatic = true;
	}
	if (automatic) {
		for (const auto& [vaddr, mapping]: m_mappings) {
			const auto first = std::max(start, mapping.start_addr);
			const auto last  = std::min(end, mapping.start_addr + mapping.size);
			if (first < last) {
				RemoveFreeRange(m_automatic_free, first, last - first);
			}
		}
	}
}

bool PhysicalMemory::Release(uint64_t start, size_t len) {
	Common::LockGuard lock(m_mutex);

	auto next = m_physical.upper_bound(start);
	if (next == m_physical.begin()) {
		return false;
	}
	auto       it    = std::prev(next);
	const auto block = it->second;
	if (len == 0 || block.kind == AllocationKind::Pooled || start < block.start_addr ||
	    start >= block.start_addr + block.size || len > block.start_addr + block.size - start) {
		return false;
	}

	if (block.kind == AllocationKind::Automatic) {
		RemoveFreeRange(m_automatic_free, start, len);
	}
	if (block.start_addr < start) {
		it->second.size = start - block.start_addr;
	} else {
		m_physical.erase(it);
	}
	if (start + len < block.start_addr + block.size) {
		auto right       = block;
		right.start_addr = start + len;
		right.size       = block.start_addr + block.size - right.start_addr;
		m_physical.emplace(right.start_addr, right);
	}
	AddFreeRange(m_free, start, len);
	return true;
}

bool PhysicalMemory::Map(uint64_t vaddr, uint64_t phys_addr, size_t len) {
	Common::LockGuard lock(m_mutex);

	if (vaddr == 0 || len == 0 || UINT64_MAX - vaddr < len || !CanMapDirect(phys_addr, len)) {
		return false;
	}
	auto next = m_mappings.lower_bound(vaddr);
	if ((next != m_mappings.end() && next->first < vaddr + len) ||
	    (next != m_mappings.begin() &&
	     std::prev(next)->first + std::prev(next)->second.size > vaddr)) {
		return false;
	}

	g_physical_mapping_edits.fetch_add(1, std::memory_order_acq_rel);
	const auto view = m_mappings.emplace_hint(next, vaddr, Mapping {phys_addr, len});
	IndexView(vaddr, view->second, true);
	RemoveFreeRange(m_automatic_free, phys_addr, len);
	return true;
}

bool PhysicalMemory::CanMapDirect(uint64_t phys_addr, size_t len) {
	return GetAllocatedSpan(phys_addr, len, false, nullptr);
}

bool PhysicalMemory::ReleasePoolExpansion(uint64_t phys_addr, size_t len) {
	Common::LockGuard lock(m_mutex);
	const auto        it = m_physical.find(phys_addr);
	if (it == m_physical.end() || it->second.kind != AllocationKind::Pooled ||
	    it->second.size != len) {
		return false;
	}
	m_physical.erase(it);
	AddFreeRange(m_free, phys_addr, len);
	return true;
}

bool PhysicalMemory::GetAllocatedSpan(uint64_t phys_addr, size_t len, bool skip_gaps,
                                      std::vector<AllocatedBlock>* blocks, size_t limit) {
	if (blocks != nullptr) {
		blocks->clear();
	}
	if (len == 0 || UINT64_MAX - phys_addr < len) {
		return false;
	}

	Common::LockGuard lock(m_mutex);
	const auto        end     = phys_addr + len;
	auto              current = phys_addr;
	auto              block   = m_physical.upper_bound(phys_addr);
	if (block != m_physical.begin()) {
		--block;
	}
	for (; block != m_physical.end() && block->second.start_addr < end; ++block) {
		const auto block_end = block->second.start_addr + block->second.size;
		if (block_end <= current) {
			continue;
		}
		if (block->second.kind == AllocationKind::Pooled ||
		    (!skip_gaps && current < block->second.start_addr)) {
			return false;
		}
		auto part       = block->second;
		part.start_addr = std::max(current, part.start_addr);
		current         = std::min(end, block_end);
		part.size       = current - part.start_addr;
		if (blocks != nullptr) {
			if (blocks->size() == limit) {
				blocks->clear();
				return false;
			}
			blocks->push_back(part);
		}
	}
	return skip_gaps || current == end;
}

// Return the first mapping beginning at or after vaddr, splitting a containing interval.
std::map<uint64_t, PhysicalMemory::Mapping>::iterator PhysicalMemory::SplitMapping(uint64_t vaddr) {
	auto next = m_mappings.lower_bound(vaddr);
	if (next != m_mappings.end() && next->first == vaddr) {
		return next;
	}
	if (next != m_mappings.begin()) {
		auto       previous = std::prev(next);
		const auto offset   = vaddr - previous->first;
		if (offset < previous->second.size) {
			const Mapping right {previous->second.start_addr + offset,
			                     previous->second.size - offset};
			g_physical_mapping_edits.fetch_add(1, std::memory_order_acq_rel);
			IndexView(previous->first, previous->second, false);
			next                  = m_mappings.emplace_hint(next, vaddr, right);
			previous->second.size = offset;
			IndexView(previous->first, previous->second, true);
			IndexView(vaddr, right, true);
#if defined(KYTY_FEX_GUEST)
			previous->second.guard_restored = false; // a restore witness never survives a split
#endif
		}
	}
	return next;
}

bool PhysicalMemory::Unmap(uint64_t vaddr, uint64_t size) {
	Common::LockGuard lock(m_mutex);
	if (size == 0 || UINT64_MAX - vaddr < size) {
		return false;
	}
	const auto end   = vaddr + size;
	auto       first = m_mappings.upper_bound(vaddr);
	if (first != m_mappings.begin()) {
		--first;
	}
	// Validate the complete span before changing any ownership records.
	auto current = vaddr;
	for (auto it = first; current < end; ++it) {
		if (it == m_mappings.end() || it->first > current ||
		    current >= it->first + it->second.size) {
			return false;
		}
		current = std::min(end, it->first + it->second.size);
	}
	g_physical_mapping_edits.fetch_add(1, std::memory_order_acq_rel);
	const auto last = SplitMapping(end);
	first           = SplitMapping(vaddr);
	while (first != last) {
		const auto removed = first->second;
		IndexView(first->first, removed, false);
		first = m_mappings.erase(first);
		ReclaimAutomatic(removed.start_addr, removed.size);
	}
	return true;
}

bool PhysicalMemory::Find(uint64_t phys_addr, AllocatedBlock* out) {
	EXIT_IF(out == nullptr);

	Common::LockGuard lock(m_mutex);

	auto following = m_physical.upper_bound(phys_addr);
	if (following != m_physical.begin()) {
		const auto& block = std::prev(following)->second;
		if (phys_addr < block.start_addr + block.size) {
			*out = block;
			return true;
		}
	}

	return false;
}

// X86ModelFindMemo: one complete answer of this thread, with the two counts it was walked under.
struct FindMemo {
	uint64_t                          phys = 0, len = 0, ranges = 0, edits = 0;
	std::vector<VirtualRanges::Range> answer;
};
std::vector<VirtualRanges::Range> PhysicalMemory::FindMappings(uint64_t phys_addr, size_t len, bool* consistent) {
	using Graphics::PerfStats::Counter;
	// KYTY_PERF_STATS=1, with or without the bit: every walk counted and timed by caller class (printed by no report).
	const auto walk = [&](bool* walk_consistent) {
		if (!Graphics::PerfStats::Enabled()) return FindMappingsWalk(phys_addr, len, walk_consistent);
		const auto started = std::chrono::steady_clock::now();
		auto       answer  = FindMappingsWalk(phys_addr, len, walk_consistent);
		const auto site    = t_find_site == FindSite::Qualify ? Counter::X86FindQualifyCalls : t_find_site == FindSite::View ? Counter::X86FindViewCalls : Counter::X86FindOtherCalls;
		Graphics::PerfStats::Add(site, 1);
		Graphics::PerfStats::Add(Counter(uint32_t(site) + 1), uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
		return answer;
	};
	if (!Common::GuestMemory::X86ModelFindMemo()) return walk(consistent);
	[[maybe_unused]] static const bool witness = [] { std::fprintf(stderr, "X86_MODEL bit=524288 active check=%u\n", 0u); return true; }();
	static thread_local std::array<FindMemo, 64> memo {};
	// Each count advances under its own lock before its edit (VirtualRanges::Edited, PhysicalMemory::Map/Unmap/SplitMapping):
	// an answer walked with both unchanged across it holds until one advances.
	const auto counts = [] { return std::pair {VirtualRangesGeneration(), g_physical_mapping_edits.load(std::memory_order_acquire)}; };
	auto&      slot   = memo[(((phys_addr >> 14u) ^ (uint64_t(len) * 0x9e3779b97f4a7c15ull)) * 0xc2b2ae3d27d4eb4full) >> 58u];
	const auto before = counts();
	const bool same_key = slot.len != 0 && slot.phys == phys_addr && slot.len == len;
	const bool hit      = same_key && slot.ranges == before.first && slot.edits == before.second;
	if (hit) {
		Graphics::PerfStats::Add(Counter::X86FindHit, 1);
		if (consistent != nullptr) *consistent = true;
		return slot.answer;
	}
	Graphics::PerfStats::Add(same_key ? Counter::X86FindStale : Counter::X86FindMiss, 1);
	bool       published = true;
	auto       mappings  = walk(&published);
	const bool stable    = counts() == before;
	if (!published) {
		// Never kept. With `consistent`, the walk's refusal; without it, the walk again, which exits on a view still unpublished.
		Graphics::PerfStats::Add(Counter::X86FindUnpublished, 1);
		if (consistent != nullptr) {
			*consistent = false;
			return {};
		}
		return walk(nullptr);
	}
	if (stable) {
		slot = {phys_addr, uint64_t(len), before.first, before.second, mappings};
		Graphics::PerfStats::Add(Counter::X86FindStored, 1);
	}
	if (consistent != nullptr) *consistent = true;
	return mappings;
}

std::vector<VirtualRanges::Range> PhysicalMemory::FindMappingsWalk(uint64_t phys_addr, size_t len, bool* consistent) {
	Common::LockGuard lock(m_mutex);
	return FindMappingsUnlocked(phys_addr, len, consistent);
}

// Caller holds m_mutex. The addresses of the mappings that overlap [phys_addr, phys_addr + len), in address order.
std::vector<uint64_t> PhysicalMemory::IndexedViews(uint64_t phys_addr, uint64_t len, uint64_t* visited) const {
	std::vector<uint64_t> found;
	const auto            end = UINT64_MAX - phys_addr < len ? UINT64_MAX : phys_addr + len;
	for (size_t i = 0; i < m_by_physical.size(); i++) {
		const auto& views = m_by_physical[i];
		if (views.empty()) {
			continue;
		}
		// A view of this set that reaches phys_addr starts less than its size, at most `reach`, before it.
		const uint64_t reach = UINT64_MAX >> (63u - i);
		const uint64_t from  = phys_addr > reach ? phys_addr - reach : 0;
		for (auto it = views.lower_bound({from, 0}); it != views.end() && it->first < end; ++it) {
			++*visited;
			const auto mapping = m_mappings.find(it->second);
			if (VirtualRangesOverlap(phys_addr, len, mapping->second.start_addr, mapping->second.size)) {
				found.push_back(it->second);
			}
		}
	}
	std::sort(found.begin(), found.end());
	return found;
}

// Caller holds m_mutex. The views of [phys_addr, phys_addr + len) in vaddr order, from the index (KYTY_VIEW_INDEX) or from
// a walk of every mapping.
std::vector<VirtualRanges::Range> PhysicalMemory::FindMappingsUnlocked(uint64_t phys_addr, size_t len, bool* consistent) {
	if (consistent != nullptr) {
		*consistent = true;
	}

	ViewSearch                        search;
	std::vector<VirtualRanges::Range> mappings;
	std::vector<VirtualRanges::Range> parts;
	const auto                        visit = [&](uint64_t vaddr, const Mapping& mapping) {
		if (!VirtualRangesOverlap(phys_addr, len, mapping.start_addr, mapping.size)) {
			return true;
		}
		const auto overlap_start = std::max(phys_addr, mapping.start_addr);
		const auto overlap_end   = std::min(phys_addr + len, mapping.start_addr + mapping.size);
		const bool published = g_virtual_ranges->QuerySpan(vaddr + overlap_start - mapping.start_addr,
		                                                   overlap_end - overlap_start, &parts) &&
		                       std::all_of(parts.begin(), parts.end(), [](const auto& part) {
			                       return part.type == VirtualRangeType::Direct;
		                       });
		if (!published && consistent != nullptr) {
			*consistent = false;
			return false;
		}
		EXIT_IF(!published);
		mappings.insert(mappings.end(), parts.begin(), parts.end());
		return true;
	};
	if (ViewIndexAnswers()) {
		for (const auto vaddr: IndexedViews(phys_addr, len, &search.visited)) {
			if (!visit(vaddr, m_mappings.find(vaddr)->second)) {
				return {};
			}
		}
		return mappings;
	}
	if (ViewIndexMode() == 2) {
		std::vector<uint64_t> walked;
		for (const auto& [vaddr, mapping]: m_mappings) {
			if (VirtualRangesOverlap(phys_addr, len, mapping.start_addr, mapping.size)) {
				walked.push_back(vaddr);
			}
		}
		const auto indexed = IndexedViews(phys_addr, len, &search.visited);
		if (indexed != walked) {
			EXIT("KYTY_VIEW_INDEX=2: physical 0x%016" PRIx64 " size 0x%016" PRIx64 ": %zu views indexed, %zu walked\n",
			     phys_addr, static_cast<uint64_t>(len), indexed.size(), walked.size());
		}
		g_view_search.checked.fetch_add(1, std::memory_order_relaxed);
	}
	for (const auto& [vaddr, mapping]: m_mappings) {
		search.visited++;
		if (!visit(vaddr, mapping)) {
			return {};
		}
	}
	return mappings;
}

bool FlexibleMemory::Map(uint64_t vaddr, size_t len, VirtualMemory::Mode mode) {
	Common::LockGuard lock(m_mutex);
	if (len == 0 || len > Size() - std::min(Size(), m_allocated_total)) {
		return false;
	}

	std::vector<Mapping> blocks;
	auto                 current   = vaddr;
	auto                 remaining = static_cast<uint64_t>(len);
	for (const auto& [backing_offset, free_size]: m_free) {
		if (remaining == 0) break;
		const auto chunk = std::min(remaining, free_size);
		blocks.push_back({current, chunk, backing_offset});
		current += chunk;
		remaining -= chunk;
	}
	if (remaining != 0) return false;

	for (const auto& block: blocks) {
		const auto reused = block.backing_offset < m_backing_high_water
		                        ? std::min(block.size, m_backing_high_water - block.backing_offset)
		                        : 0;
		if (reused != 0) {
			g_guest_address_space->ZeroBacking(block.backing_offset, reused);
		}
		m_backing_high_water = std::max(m_backing_high_water, block.backing_offset + block.size);
		// The caller validated the target; failing here is an emulator fault.
		EXIT_IF(!g_guest_address_space->MapBacking(block.vaddr, block.size, block.backing_offset,
		                                           mode));
		RemoveFreeRange(m_free, block.backing_offset, block.size);
		EXIT_IF(!m_mappings.emplace(block.vaddr, block).second);
	}
	m_allocated_total += len;
	return true;
}

bool FlexibleMemory::Unmap(uint64_t vaddr, uint64_t size) {
	Common::LockGuard lock(m_mutex);
	if (size == 0 || UINT64_MAX - vaddr < size) return false;

	const auto end   = vaddr + size;
	auto       first = m_mappings.upper_bound(vaddr);
	if (first == m_mappings.begin()) return false;
	--first;
	auto current = vaddr;
	for (auto it = first; it != m_mappings.end() && current < end; ++it) {
		const auto& block = it->second;
		if (block.vaddr > current || current >= block.vaddr + block.size) return false;
		current = std::min(end, block.vaddr + block.size);
	}
	if (current != end || !g_guest_address_space->UnmapBacking(vaddr, size)) return false;

	for (auto it = first; it != m_mappings.end() && it->first < end;) {
		const auto block     = it->second;
		const auto block_end = block.vaddr + block.size;
		const auto cut_start = std::max(vaddr, block.vaddr);
		const auto cut_end   = std::min(end, block_end);
		it                   = m_mappings.erase(it);
		AddFreeRange(m_free, block.backing_offset + cut_start - block.vaddr, cut_end - cut_start);
		if (block.vaddr < cut_start) {
			m_mappings.emplace(
			    block.vaddr, Mapping {block.vaddr, cut_start - block.vaddr, block.backing_offset});
		}
		if (cut_end < block_end) {
			m_mappings.emplace(cut_end, Mapping {cut_end, block_end - cut_end,
			                                     block.backing_offset + cut_end - block.vaddr});
		}
	}
	EXIT_IF(size > m_allocated_total);
	m_allocated_total -= size;
	return true;
}

uint64_t FlexibleMemory::Available() {
	Common::LockGuard lock(m_mutex);

	return (Size() >= m_allocated_total ? Size() - m_allocated_total : 0);
}

void FlexibleMemory::Charge(uint64_t size) {
	Common::LockGuard lock(m_mutex);

	m_allocated_total += size;
}

void FlexibleMemory::Release(uint64_t size) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(size > m_allocated_total);
	m_allocated_total -= size;
}

void PooledMemory::Expand(uint64_t phys_addr, uint64_t size) {
	AddFreeRange(m_free, phys_addr, size);
}

bool PooledMemory::ReleaseExpansion(uint64_t phys_addr, uint64_t size) {
	auto next = m_free.upper_bound(phys_addr);
	if (next == m_free.begin()) return false;
	const auto range = std::prev(next);
	if (!GuestFreeRangeContains(range->first, range->second, phys_addr, size)) return false;
	RemoveFreeRange(m_free, phys_addr, size);
	return true;
}

bool PooledMemory::Allocate(uint64_t vaddr, uint64_t size, std::vector<Mapping>* mappings) {
	EXIT_IF(mappings == nullptr);
	mappings->clear();
	if (vaddr == 0 || size == 0 || UINT64_MAX - vaddr < size) return false;

	auto current   = vaddr;
	auto remaining = size;
	for (const auto& [start, free_size]: m_free) {
		if (remaining == 0) break;
		const auto part_size = std::min(free_size, remaining);
		mappings->push_back({current, part_size, start});
		current += part_size;
		remaining -= part_size;
	}
	if (remaining != 0) {
		mappings->clear();
		return false;
	}
	for (const auto& mapping: *mappings) {
		RemoveFreeRange(m_free, mapping.phys_addr, mapping.size);
		EXIT_IF(!m_mappings.emplace(mapping.vaddr, mapping).second);
	}
	return true;
}

bool PooledMemory::Release(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0 || size == 0 || UINT64_MAX - vaddr < size) return false;

	const auto end   = vaddr + size;
	auto       first = m_mappings.upper_bound(vaddr);
	if (first == m_mappings.begin()) return false;
	--first;
	auto current = vaddr;
	for (auto it = first; it != m_mappings.end() && current < end; ++it) {
		const auto& mapping = it->second;
		if (mapping.vaddr > current || current >= mapping.vaddr + mapping.size) return false;
		current = std::min(end, mapping.vaddr + mapping.size);
	}
	if (current != end) return false;

	for (auto it = first; it != m_mappings.end() && it->first < end;) {
		const auto mapping     = it->second;
		const auto mapping_end = mapping.vaddr + mapping.size;
		const auto cut_start   = std::max(vaddr, mapping.vaddr);
		const auto cut_end     = std::min(end, mapping_end);
		it                     = m_mappings.erase(it);
		AddFreeRange(m_free, mapping.phys_addr + cut_start - mapping.vaddr, cut_end - cut_start);
		if (mapping.vaddr < vaddr) {
			m_mappings.emplace(mapping.vaddr,
			                   Mapping {mapping.vaddr, vaddr - mapping.vaddr, mapping.phys_addr});
		}
		if (end < mapping_end) {
			m_mappings.emplace(
			    end, Mapping {end, mapping_end - end, mapping.phys_addr + end - mapping.vaddr});
		}
	}
	return true;
}

uint64_t PooledMemory::Available() {
	uint64_t available = 0;
	for (const auto& [_, size]: m_free)
		available += size;
	return available;
}

// The ABI entry points and batch operations hold g_memory_operation_mutex.
static bool IsReservedSpan(uint64_t start, uint64_t size,
                           VirtualRangeType expected = VirtualRangeType::Reserved) {
	std::vector<VirtualRanges::Range> ranges;
	return g_virtual_ranges->QuerySpan(start, size, &ranges) &&
	       std::all_of(ranges.begin(), ranges.end(),
	                   [expected](const auto& range) { return range.type == expected; });
}

static int MapFlexibleMemory(void** addr_in_out, size_t len, int prot, int flags,
                             const char* name) {
	EXIT_NOT_IMPLEMENTED(addr_in_out == nullptr);

	constexpr size_t   PAGE_SIZE                = 0x4000;
	constexpr size_t   MAXIMUM_NAME_SIZE        = 32;
	constexpr uint64_t DEFAULT_PS5_BASE         = 0x200000000;
	constexpr uint32_t GUEST_MAP_FIXED          = 0x10;
	constexpr uint32_t GUEST_MAP_NO_OVERWRITE   = 0x80;
	constexpr uint32_t GUEST_MAP_DMEM_COMPAT    = 0x400;
	constexpr uint32_t GUEST_MAP_UNKNOWN_8000   = 0x8000;
	constexpr uint32_t GUEST_MAP_NO_COALESCE    = 0x400000;
	constexpr uint32_t GUEST_MAP_ALIGNMENT_MASK = 0xff000000;
	constexpr uint32_t SUPPORTED_MAP_BITS       = GUEST_MAP_FIXED | GUEST_MAP_NO_OVERWRITE |
	                                              GUEST_MAP_DMEM_COMPAT | GUEST_MAP_UNKNOWN_8000 |
	                                              GUEST_MAP_NO_COALESCE | GUEST_MAP_ALIGNMENT_MASK;

	if (len == 0 || (len & (PAGE_SIZE - 1)) != 0) {
		return KERNEL_ERROR_EINVAL;
	}
	if (len > g_flexible_memory->Available()) {
		return KERNEL_ERROR_ENOMEM;
	}

	if (name == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (std::strlen(name) >= MAXIMUM_NAME_SIZE) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	const auto map_flags       = static_cast<uint32_t>(flags);
	const auto alignment_shift = (map_flags & GUEST_MAP_ALIGNMENT_MASK) >> 24u;
	if ((map_flags & ~SUPPORTED_MAP_BITS) != 0 ||
	    (alignment_shift != 0 && (alignment_shift < 14 || alignment_shift > 31))) {
		LOGF_COLOR(Log::Color::Red, "\t unsupported flags = 0x%08" PRIx32 "\n", map_flags);
		return KERNEL_ERROR_EINVAL;
	}
	const uint64_t map_alignment =
	    alignment_shift != 0 ? uint64_t {1} << alignment_shift : PAGE_SIZE;

	VirtualMemory::Mode mode     = VirtualMemory::Mode::NoAccess;

	if (!DecodeMemoryProtection(prot, &mode)) {
		EXIT("unknown prot: %d\n", prot);
	}

	// Guest threads may use a mapping that MAP_FIXED replaces: until the new one is in place,
	// their faults wait and are retried (WaitBackingRemap).
	std::optional<TransientUnmapWindows::Scope> replacing;

	auto     in_addr         = reinterpret_cast<uint64_t>(*addr_in_out);
	uint64_t out_addr        = 0;
	bool     reserved_target = false;
	DirectCpuMutation mutation;


	if ((flags & GUEST_MAP_FIXED) != 0) {
		if (in_addr == 0 || (in_addr & (PAGE_SIZE - 1)) != 0 ||
		    (in_addr & (map_alignment - 1u)) != 0) {
			return KERNEL_ERROR_EINVAL;
		}
		in_addr = RelocateFixedIdentity(in_addr, len, map_alignment);
		if ((flags & GUEST_MAP_NO_OVERWRITE) != 0 && g_virtual_ranges->HasOverlap(in_addr, len)) {
			return KERNEL_ERROR_ENOMEM;
		}
		if (DirectPm4UnmapBusy(in_addr,len) || !mutation.Begin(in_addr,len)) return KERNEL_ERROR_EBUSY;
		if (!IsReservedSpan(in_addr, len)) {
			replacing.emplace(in_addr, in_addr + len);
			const int result = ReplaceFixedRangeWithReserved(in_addr, len);
			if (result != OK) {
				return result;
			}
		}
		UnmapGpuRange(in_addr, len, FreshGpuUnmapOrigin(), true);
		reserved_target = true;
		out_addr        = in_addr;
	} else {
		const auto search_addr = (in_addr != 0 ? in_addr : DEFAULT_PS5_BASE);
		out_addr               = FindGuestFreeRange(search_addr, len, map_alignment);
		if (out_addr != 0) {
			UnmapGpuRange(out_addr, len, FreshGpuUnmapOrigin());
		}
	}

	*addr_in_out = reinterpret_cast<void*>(out_addr);

	if (out_addr == 0) {
		return KERNEL_ERROR_ENOMEM;
	}

	if (!g_flexible_memory->Map(out_addr, len, mode)) {
		LOGF_COLOR(Log::Color::Red, "\t [Fail]\n");
		return KERNEL_ERROR_ENOMEM;
	}

	const bool published = reserved_target
	                           ? g_virtual_ranges->ReplaceSpan(
	                                 out_addr, len, VirtualRangeType::Reserved, 0, prot, 0,
	                                 VirtualRangeType::Flexible, name,
	                                 (map_flags & GUEST_MAP_NO_COALESCE) != 0)
	                           : g_virtual_ranges->Add(out_addr, len, 0, prot, 0,
	                                                   VirtualRangeType::Flexible, name,
	                                                   (map_flags & GUEST_MAP_NO_COALESCE) != 0);
	EXIT_IF(!published);

	LOGF("\t in_addr  = 0x%016" PRIx64 "\n"
	     "\t out_addr = 0x%016" PRIx64 "\n"
	     "\t size     = %" PRIu64 "\n"
	     "\t mode     = %s\n"
	     "\t flags    = 0x%08" PRIx32 "\n"
	     "\t name     = %s\n",
	     in_addr, out_addr, len, magic_enum::enum_name(mode), static_cast<uint32_t>(flags), name);

	MapGpuRange(out_addr, len);

	if (g_alloc_callback != nullptr) {
		g_alloc_callback(out_addr, len);
	}

	return OK;
}

int32_t KYTY_SYSV_ABI KernelMapNamedFlexibleMemory(void** addr_in_out, size_t len, int prot,
                                                   int flags, const char* name) {
	PRINT_NAME();
	MEM_CALLER("map_named_flexible", len, len, static_cast<uint64_t>(prot),
	           static_cast<uint64_t>(flags));
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return MapFlexibleMemory(addr_in_out, len, prot, flags, name);
}

int KYTY_SYSV_ABI KernelMapFlexibleMemory(void** addr_in_out, size_t len, int prot, int flags) {
	PRINT_NAME();
	MEM_CALLER("map_flexible", len, len, static_cast<uint64_t>(prot), static_cast<uint64_t>(flags));
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return MapFlexibleMemory(addr_in_out, len, prot, flags, "");
}

int KYTY_SYSV_ABI KernelSetPrtAperture(int index, void* addr, size_t len) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	const auto address = reinterpret_cast<uint64_t>(addr);

	LOGF("\t index = %d\n"
	     "\t addr  = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n",
	     index, address, static_cast<uint64_t>(len));

	if (index < 0 || index > PRT_APERTURE_MAX_INDEX) {
		return KERNEL_ERROR_EINVAL;
	}

	if (len != 0 && (address == 0 || (address & (PRT_PAGE_SIZE - 1u)) != 0 ||
	                 (len & (PRT_PAGE_SIZE - 1u)) != 0 || address < PRT_APERTURE_START ||
	                 len > PRT_APERTURE_END - address)) {
		return KERNEL_ERROR_EINVAL;
	}

	PrtAperture old {};
	{
		Common::LockGuard lock(g_prt_aperture_mutex);
		old = g_prt_apertures[static_cast<size_t>(index)];
	}
	if (old.size != 0) {
		UnmapGpuRange(old.address, old.size);
	}
	{
		Common::LockGuard lock(g_prt_aperture_mutex);
		g_prt_apertures[static_cast<size_t>(index)] =
		    len == 0 ? PrtAperture {} : PrtAperture {address, static_cast<uint64_t>(len)};
	}
	if (len != 0) {
		MapGpuRange(address, len);
	}

	LOGF_COLOR(Log::Color::Green, "\t[Ok]\n");

	return OK;
}

int KYTY_SYSV_ABI KernelGetPrtAperture(int index, void** addr, size_t* len) {
	PRINT_NAME();

	LOGF("\t index = %d\n"
	     "\t addr  = %p\n"
	     "\t len   = %p\n",
	     index, static_cast<void*>(addr), static_cast<void*>(len));

	if (index < 0 || index > PRT_APERTURE_MAX_INDEX) {
		return KERNEL_ERROR_EINVAL;
	}

	if (addr == nullptr || len == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	PrtAperture aperture {};
	{
		Common::LockGuard lock(g_prt_aperture_mutex);
		aperture = g_prt_apertures[static_cast<size_t>(index)];
	}

	*addr = reinterpret_cast<void*>(aperture.address);
	*len  = static_cast<size_t>(aperture.size);

	LOGF_COLOR(Log::Color::Green,
	           "\t *addr = 0x%016" PRIx64 "\n"
	           "\t *len  = 0x%016" PRIx64 "\n"
	           "\t[Ok]\n",
	           aperture.address, aperture.size);

	return OK;
}

// Names change in whole 16 KiB pages, like protections.
static int RenameVirtualRange(uint64_t vaddr, uint64_t len, const char* name) {
	constexpr uint64_t page_size   = 0x4000;
	const auto         start       = vaddr & ~(page_size - 1);
	const auto         page_offset = vaddr - start;
	if (len > UINT64_MAX - (page_size - 1) - page_offset) {
		return KERNEL_ERROR_EINVAL;
	}
	if (len != 0) {
		const auto size = (page_offset + len + page_size - 1) & ~(page_size - 1);
#if defined(KYTY_FEX_GUEST)
		{
			// Any ordinary rename drops a recorded guard clear.
			Common::LockGuard physical(g_physical_memory->GetMutex());
			g_physical_memory->RenameUnlocked(start, size, name, {});
		}
#endif
		g_virtual_ranges->Rename(start, size, name);
	}
	return OK;
}

int KYTY_SYSV_ABI KernelSetVirtualRangeName(const void* addr, uint64_t len, const char* name) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	auto vaddr = reinterpret_cast<uint64_t>(addr);

	LOGF("\t addr = 0x%016" PRIx64 "\n"
	     "\t len  = 0x%016" PRIx64 "\n"
	     "\t name = %s\n",
	     vaddr, len, name != nullptr ? name : "(null)");

	if (name == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (std::strlen(name) >= KERNEL_MAXIMUM_NAME_LENGTH) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	return RenameVirtualRange(vaddr, len, name);
}

int KYTY_SYSV_ABI KernelClearVirtualRangeName(const void* addr, uint64_t len) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	auto vaddr = reinterpret_cast<uint64_t>(addr);

	LOGF("\t addr = 0x%016" PRIx64 "\n"
	     "\t len  = 0x%016" PRIx64 "\n",
	     vaddr, len);

	return RenameVirtualRange(vaddr, len, "");
}

// The caller validated the span and unmapped it from the GPU; failing here is an emulator fault.
static void UnmapMemoryOwner(const VirtualRanges::Range& range, bool keep_pool_reserved = false) {
	const auto vaddr    = range.start;
	const auto len      = range.size;
	bool       unmapped = false;
	switch (range.type) {
		case VirtualRangeType::Reserved:
		case VirtualRangeType::Prt:
		case VirtualRangeType::PoolReserved:
			unmapped = g_guest_address_space->ContainsFree(vaddr, len);
			break;
		case VirtualRangeType::Direct:
			unmapped = g_guest_address_space->UnmapBacking(vaddr, len) &&
			           g_physical_memory->Unmap(vaddr, len);
			break;
		case VirtualRangeType::Flexible: unmapped = g_flexible_memory->Unmap(vaddr, len); break;
		case VirtualRangeType::Pooled:
			unmapped = g_guest_address_space->UnmapBacking(vaddr, len) &&
			           g_pooled_memory->Release(vaddr, len);
			break;
		case VirtualRangeType::Stack:
		case VirtualRangeType::Code:
		case VirtualRangeType::Runtime:
			unmapped = g_guest_address_space->ReleaseCommitted(vaddr, len);
			break;
		// Only ReleaseJsonProjection may free a projection; reaching here stays an emulator fault.
		case VirtualRangeType::JsonProjection: break;
	}
	if (!unmapped) {
		EXIT("failed to unmap guest memory: addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n", vaddr,
		     len);
	}

	g_virtual_ranges->Remove(vaddr, len);
	if (range.type == VirtualRangeType::Code || range.type == VirtualRangeType::Runtime) {
		return;
	}
	if (keep_pool_reserved) {
		EXIT_IF(!g_virtual_ranges->Add(vaddr, len, 0, 0, 0, VirtualRangeType::PoolReserved,
		                               range.name));
	}

	if (g_free_callback != nullptr && IsCommittedRangeType(range.type)) {
		g_free_callback(vaddr, len);
	}
	if (range.type == VirtualRangeType::Pooled) {
		MemoryPoolSubtractCommitted(len);
	}
}

// A range the GPU cannot reach (Runtime or Stack, no GPU or EXEC bit, as a thread stack and its NONE guard) holds nothing a draw
// may lease. Its unmap is a runtime release a CP retry loop serves inline (ProcessOneRuntimeUnmap): the caller may hold E (HLE
// dispatch, thread exit or join section, Create) while the GPU thread runs it, and that loop waits for E.
static CommandOriginGuest ReleaseGpuUnmapOrigin(std::span<const VirtualRanges::Range> ranges) {
	const bool cpu_only = std::ranges::all_of(ranges, [](const auto& range) {
		return (range.type == VirtualRangeType::Runtime || range.type == VirtualRangeType::Stack) && (range.protection & ~(PROT_CPU_READ | PROT_CPU_WRITE)) == 0;
	});
	return cpu_only && Common::GuestMemory::FexDomain() && !Graphics::GuestGpu::IsGpuThread() ? CommandOriginGuest::RuntimeReleaseUnmap
	                                                                                                                    : CommandOriginGuest::UnmapMemory;
}

// Reserved fragments and holes hold nothing the GPU can cache, so each run of adjacent committed
// fragments is unmapped from the GPU with one call.
static void UnmapGpuRanges(const std::vector<VirtualRanges::Range>& ranges) {
	for (size_t i = 0; i < ranges.size(); i++) {
		if (IsReservedRangeType(ranges[i].type)) continue;
		const auto start = ranges[i].start;
		const auto first = i;
		auto       end   = start + ranges[i].size;
		while (i + 1 < ranges.size() && ranges[i + 1].start == end &&
		       !IsReservedRangeType(ranges[i + 1].type)) {
			end += ranges[++i].size;
		}
		UnmapGpuRange(start, end - start, ReleaseGpuUnmapOrigin(std::span(ranges).subspan(first, i + 1 - first)));
	}
}

// The ABI entry point and batch operations hold g_memory_operation_mutex.
static int UnmapMemory(uint64_t vaddr, size_t len) {
	LOGF("\t start = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n",
	     vaddr, len);

	constexpr uint64_t page_size   = 0x4000;
	constexpr uint64_t address_end = 0x800000000000;

	const uint64_t start = vaddr & ~(page_size - 1);
	const uint64_t size  = (vaddr - start + len + page_size - 1) & ~(page_size - 1);
	if (len == 0 || start < page_size || start > address_end || size > address_end - start) {
		return KERNEL_ERROR_EINVAL;
	}
	if (size == 0) {
		return OK;
	}
	std::vector<VirtualRanges::Range> ranges;
	g_virtual_ranges->QueryFragments(start, size, &ranges);
	if (std::ranges::any_of(ranges, [](const auto& range) { return range.type == VirtualRangeType::JsonProjection || range.gpu_excluded; })) return KERNEL_ERROR_EACCES;
	if (DirectPm4UnmapBusy(start,size)) return KERNEL_ERROR_EBUSY;
	DirectCpuMutation mutation;
	if (!mutation.Begin(start,size)) return KERNEL_ERROR_EBUSY;
	UnmapGpuRanges(ranges);
	for (const auto& range: ranges) {
		UnmapMemoryOwner(range);
	}
	return OK;
}

int KYTY_SYSV_ABI KernelMunmap(uint64_t vaddr, size_t len) {
	PRINT_NAME();
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return UnmapMemory(vaddr, len);
}

bool IsAmmMemoryRange(uint64_t vaddr, size_t size) {
	constexpr uint64_t page_size = 0x4000;
	return size != 0 && ((vaddr | size) & (page_size - 1)) == 0 &&
	       vaddr >= kExtendedMemoryBase && vaddr < kExtendedMemoryBase + kExtendedMemorySize &&
	       size <= kExtendedMemoryBase + kExtendedMemorySize - vaddr;
}

// A PRT range holds its addresses without physical memory; CPU access faults.
int MapPrtMemory(uint64_t vaddr, size_t size) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	if (!IsAmmMemoryRange(vaddr, size)) return KERNEL_ERROR_EINVAL;
	return ReplaceFixedRangeWithReserved(vaddr, size, VirtualRangeType::Prt);
}

int UnmapAmmMemory(uint64_t vaddr, size_t size) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	if (!IsAmmMemoryRange(vaddr, size)) return KERNEL_ERROR_EINVAL;
	if (DirectPm4UnmapBusy(vaddr,size)) return KERNEL_ERROR_EBUSY;
	DirectCpuMutation mutation;
	if (!mutation.Begin(vaddr,size)) return KERNEL_ERROR_EBUSY;

	// AMM unmap accepts holes, including a completely unmapped range.
	std::vector<VirtualRanges::Range> ranges;
	g_virtual_ranges->QueryFragments(vaddr, size, &ranges);
	UnmapGpuRanges(ranges);
	for (const auto& range: ranges) {
		UnmapMemoryOwner(range);
	}
	return OK;
}

size_t KYTY_SYSV_ABI KernelGetDirectMemorySize() {
	PRINT_NAME();

	return PhysicalMemory::Size();
}

int KYTY_SYSV_ABI KernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end,
                                                  size_t alignment, int64_t* phys_addr_out,
                                                  size_t* size_out) {
	PRINT_NAME();
	MEM_CALLER_ONCE("available_direct", static_cast<uint64_t>(search_start),
	                static_cast<uint64_t>(search_end), alignment);

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t search_start = 0x%016" PRIx64 "\n"
	     "\t search_end   = 0x%016" PRIx64 "\n"
	     "\t alignment    = 0x%016" PRIx64 "\n",
	     search_start, search_end, static_cast<uint64_t>(alignment));

	if (phys_addr_out == nullptr || size_out == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	*phys_addr_out = 0;
	*size_out      = 0;

	if (search_start < 0 || search_end < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	if (search_end <= search_start) {
		LOGF_COLOR(Log::Color::Red, "\t[Fail]\n");
		return KERNEL_ERROR_ENOMEM;
	}

	uint64_t phys_addr = 0;
	uint64_t size      = 0;
	if (!g_physical_memory->Available(static_cast<uint64_t>(search_start),
	                                  static_cast<uint64_t>(search_end), alignment, &phys_addr,
	                                  &size)) {
		LOGF_COLOR(Log::Color::Red, "\t[Fail]\n");
		return KERNEL_ERROR_ENOMEM;
	}

	*phys_addr_out = static_cast<int64_t>(phys_addr);
	*size_out      = static_cast<size_t>(size);

	LOGF_COLOR(Log::Color::Green,
	           "\t phys_addr = 0x%016" PRIx64 "\n"
	           "\t size      = 0x%016" PRIx64 "\n"
	           "\t[Ok]\n",
	           phys_addr, size);

	return OK;
}

int KYTY_SYSV_ABI KernelGetPageTableStats(int* cpu_total, int* cpu_available, int* gpu_total,
                                          int* gpu_available) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	if (cpu_total == nullptr || cpu_available == nullptr || gpu_total == nullptr ||
	    gpu_available == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	const auto used = (g_virtual_ranges != nullptr ? g_virtual_ranges->CountPageTables()
	                                               : VirtualRanges::PageTables {});

	const auto cpu_tables = g_cpu_table_memory / MAPPING_TABLE_SIZE;
	const auto gpu_tables = g_gpu_table_memory / MAPPING_TABLE_SIZE;
	*cpu_total            = static_cast<int>(cpu_tables);
	*gpu_total            = static_cast<int>(gpu_tables);
	*cpu_available        = static_cast<int>(cpu_tables - std::min(used.cpu, cpu_tables));
	*gpu_available        = static_cast<int>(gpu_tables - std::min(used.gpu, gpu_tables));

	LOGF_COLOR(Log::Color::Green,
	           "\t cpu_total     = %d\n"
	           "\t cpu_available = %d\n"
	           "\t gpu_total     = %d\n"
	           "\t gpu_available = %d\n"
	           "\t[Ok]\n",
	           *cpu_total, *cpu_available, *gpu_total, *gpu_available);

	return OK;
}

int KYTY_SYSV_ABI KernelDirectMemoryQuery(int64_t offset, int flags, void* info, size_t info_size) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t offset    = 0x%016" PRIx64 "\n"
	     "\t flags     = 0x%08" PRIx32 "\n"
	     "\t info_size = 0x%016" PRIx64 "\n",
	     offset, flags, info_size);

	struct QueryInfo {
		int64_t start;
		int64_t end;
		int     memory_type;
	};

	if (offset < 0 || (flags != 0 && flags != 1) || info_size != sizeof(QueryInfo) ||
	    info == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	auto* query_info = static_cast<QueryInfo*>(info);

	PhysicalMemory::AllocatedBlock block {};
	{
		Common::LockGuard lock(g_physical_memory->GetMutex());
		const auto&       blocks  = g_physical_memory->GetPhysicalBlocks();
		auto              current = blocks.upper_bound(static_cast<uint64_t>(offset));
		if (current != blocks.begin()) {
			auto previous = std::prev(current);
			if (static_cast<uint64_t>(offset) <
			    previous->second.start_addr + previous->second.size) {
				current = previous;
			}
		}
		if (current == blocks.end() ||
		    (flags == 0 && (static_cast<uint64_t>(offset) < current->second.start_addr ||
		                    static_cast<uint64_t>(offset) >=
		                        current->second.start_addr + current->second.size))) {
			if (flags == 1 && static_cast<uint64_t>(offset) < PhysicalMemory::Size()) {
				query_info->start       = static_cast<int64_t>(PhysicalMemory::Size());
				query_info->end         = static_cast<int64_t>(PhysicalMemory::Size());
				query_info->memory_type = 0;
				LOGF_COLOR(Log::Color::Green, "\t terminal    = true\n\t[Ok]\n");
				return OK;
			}

			LOGF_COLOR(Log::Color::Red, "\t[Fail]\n");
			return KERNEL_ERROR_EACCES;
		}

		block        = current->second;
		uint64_t end = block.start_addr + block.size;
		for (auto following = std::next(current);
		     following != blocks.end() && following->second.start_addr == end &&
		     following->second.memory_type == block.memory_type;
		     ++following) {
			end += following->second.size;
		}
		block.size = end - block.start_addr;
	}

	query_info->start       = static_cast<int64_t>(block.start_addr);
	query_info->end         = static_cast<int64_t>(block.start_addr + block.size);
	query_info->memory_type = block.memory_type;

	LOGF_COLOR(Log::Color::Green,
	           "\t start       = %016" PRIx64 "\n"
	           "\t end         = %016" PRIx64 "\n"
	           "\t memory_type = %d\n"
	           "\t[Ok]\n",
	           query_info->start, query_info->end, query_info->memory_type);

	return OK;
}

int AllocateDirectMemory(int64_t search_start, int64_t search_end, size_t len, size_t alignment,
                         int memory_type, int64_t* phys_addr_out, bool automatic) {

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t search_start = 0x%016" PRIx64 "\n"
	     "\t search_end   = 0x%016" PRIx64 "\n"
	     "\t len          = 0x%016" PRIx64 "\n"
	     "\t alignment    = 0x%016" PRIx64 "\n"
	     "\t memory_type  = %d\n",
	     search_start, search_end, len, alignment, memory_type);

	constexpr uint64_t PAGE_SIZE = 0x4000;
	if (search_start < 0 || search_end <= search_start || len == 0 ||
	    (len & (PAGE_SIZE - 1u)) != 0 || (alignment != 0 && (alignment & (PAGE_SIZE - 1u)) != 0) ||
	    phys_addr_out == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	uint64_t addr = 0;
	const auto kind = automatic ? PhysicalMemory::AllocationKind::Automatic
	                            : PhysicalMemory::AllocationKind::Direct;
	if (!g_physical_memory->Alloc(search_start, search_end, len, alignment, &addr, memory_type,
	                              kind)) {
		LOGF_COLOR(Log::Color::Red, "\t[Fail]\n");
		return KERNEL_ERROR_EAGAIN;
	}

	*phys_addr_out = static_cast<int64_t>(addr);

	LOGF_COLOR(Log::Color::Green, "\tphys_addr    = %016" PRIx64 "\n\t[Ok]\n", addr);

	return OK;
}

int KYTY_SYSV_ABI KernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t len,
                                             size_t alignment, int memory_type,
                                             int64_t* phys_addr_out) {
	PRINT_NAME();
	MEM_CALLER("allocate_direct", len, len, alignment, static_cast<uint64_t>(memory_type));
	return AllocateDirectMemory(search_start, search_end, len, alignment, memory_type,
	                            phys_addr_out);
}

int KYTY_SYSV_ABI KernelAllocateMainDirectMemory(size_t len, size_t alignment, int memory_type,
                                                 int64_t* phys_addr_out) {
	PRINT_NAME();
	MEM_CALLER("allocate_main_direct", len, len, alignment, static_cast<uint64_t>(memory_type));

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t len          = 0x%016" PRIx64 "\n"
	     "\t alignment    = 0x%016" PRIx64 "\n"
	     "\t memory_type  = %d\n",
	     len, alignment, memory_type);

	return KernelAllocateDirectMemory(0, static_cast<int64_t>(PhysicalMemory::Size()), len,
	                                  alignment, memory_type, phys_addr_out);
}

static int ReleaseDirectMemoryInternal(int64_t start, size_t len, bool skip_gaps) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	if (DirectPm4Busy(static_cast<uint64_t>(start),len,true)) return KERNEL_ERROR_EBUSY;
	for (const auto& alias:g_physical_memory->FindMappings(start,len)) if (DirectPm4UnmapBusy(alias.start,alias.size)) return KERNEL_ERROR_EBUSY;
	DirectCpuMutation mutation;
	if (!mutation.Begin(0,0,static_cast<uint64_t>(start),len,true,true)) return KERNEL_ERROR_EBUSY;

	PhysicalMemory::AllocatedBlock allocation {};
	if (g_physical_memory->Find(static_cast<uint64_t>(start), &allocation) &&
	    allocation.start_addr == static_cast<uint64_t>(start) && allocation.size == len &&
	    allocation.kind == PhysicalMemory::AllocationKind::Pooled) {
		if (!g_pooled_memory->ReleaseExpansion(static_cast<uint64_t>(start), len)) {
			return KERNEL_ERROR_EACCES;
		}
		if (!g_physical_memory->ReleasePoolExpansion(static_cast<uint64_t>(start), len)) {
			EXIT("failed to release physical pool expansion\n");
		}
		return OK;
	}

	std::vector<PhysicalMemory::AllocatedBlock> allocated_span;
	if (!g_physical_memory->GetAllocatedSpan(static_cast<uint64_t>(start), len, skip_gaps,
	                                         &allocated_span)) {
		return KERNEL_ERROR_EACCES;
	}

	// Validation precedes the first unmap; failing after it is an emulator fault.
	const auto mapped_aliases = g_physical_memory->FindMappings(start, len);
	UnmapGpuRanges(mapped_aliases);
	for (const auto& alias: mapped_aliases) {
		UnmapMemoryOwner(alias);
	}

	for (const auto& block: allocated_span) {
		EXIT_IF(!g_physical_memory->Release(block.start_addr, block.size));
		if (g_guest_address_space != nullptr) {
			g_guest_address_space->DiscardBacking(block.start_addr, block.size);
		}
	}

	return OK;
}

static int ValidateDirectReleaseRange(int64_t start, size_t len) {
	constexpr uint64_t PAGE_SIZE = 0x4000;
	return start < 0 || (static_cast<uint64_t>(start) & (PAGE_SIZE - 1u)) != 0 ||
	               (len & (PAGE_SIZE - 1u)) != 0
	           ? KERNEL_ERROR_EINVAL
	           : OK;
}

int KYTY_SYSV_ABI KernelReleaseDirectMemory(int64_t start, size_t len) {
	PRINT_NAME();

	LOGF("\t start = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n",
	     start, len);

	const int validation = ValidateDirectReleaseRange(start, len);
	if (validation != OK) {
		return validation;
	}
	if (len != 0) {
		// An unchecked release frees the allocated parts and skips the unallocated ones.
		const int result=ReleaseDirectMemoryInternal(start,len,true);
		if (result==KERNEL_ERROR_EBUSY) return result;
	}
	return OK;
}

int KYTY_SYSV_ABI KernelCheckedReleaseDirectMemory(int64_t start, size_t len) {
	PRINT_NAME();

	LOGF("\t start = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n",
	     start, len);

	const int validation = ValidateDirectReleaseRange(start, len);
	if (validation != OK || len == 0) {
		return validation;
	}

	const int result = ReleaseDirectMemoryInternal(start, len, false);
	return result == KERNEL_ERROR_EACCES ? KERNEL_ERROR_ENOENT : result;
}

#if defined(KYTY_FEX_GUEST)
const char* ReleaseUnmappedDirectGuest(int64_t start, size_t len, bool checked, int* result) {
	const int validation = ValidateDirectReleaseRange(start, len);
	if (validation != OK || len == 0) {
		*result = validation;
		return nullptr;
	}
	if (uint64_t(start) > UINT64_MAX - len) return "DIRECT_RELEASE_RANGE_OVERFLOW";
	std::lock_guard lock(g_memory_operation_mutex);
	if (!g_physical_memory) return "DIRECT_RELEASE_TABLE";
	std::vector<PhysicalMemory::AllocatedBlock> allocated;
	if (!g_physical_memory->GetAllocatedSpan(uint64_t(start), len, true, &allocated) ||
	    std::ranges::any_of(allocated, [](const auto& block) { return block.kind != PhysicalMemory::AllocationKind::Direct; })) {
		return "DIRECT_RELEASE_ALLOCATION_KIND";
	}
	bool consistent = false;
	const auto aliases = g_physical_memory->FindMappings(uint64_t(start), len, &consistent);
	if (!consistent) {
		std::fprintf(stderr, "DIRECT_RELEASE_VIEWS_INCONSISTENT start=%llx len=%llx\n", (unsigned long long)start, (unsigned long long)len);
		return "DIRECT_RELEASE_VIEWS_INCONSISTENT";
	}
	if (!aliases.empty()) {
		const auto& alias = aliases.front();
		std::fprintf(stderr, "DIRECT_RELEASE_LIVE_ALIAS start=%llx len=%llx aliases=%zu address=%llx size=%llx offset=%llx prot=%x\n", (unsigned long long)start, (unsigned long long)len, aliases.size(), (unsigned long long)alias.start, (unsigned long long)alias.size, (unsigned long long)alias.offset, unsigned(alias.protection));
		return "DIRECT_RELEASE_LIVE_ALIAS";
	}
	*result = checked ? KernelCheckedReleaseDirectMemory(start, len) : KernelReleaseDirectMemory(start, len);
	return nullptr;
}

// The caller holds g_memory_operation_mutex. Invalid arguments leave *rounded 0 and set *result; any other outcome is a
// named refusal or fragments the guest may unmap: Reserved, Direct and Flexible views without code. As in UnmapMemory, the
// span starts at the page of address and may hold holes; *rounded counts from that page.
static const char* UnmapGuestRanges(uint64_t address, size_t len, uint64_t* rounded, std::vector<VirtualRanges::Range>* ranges, int* result) {
	constexpr uint64_t page        = 0x4000;
	constexpr uint64_t address_end = 0x800000000000;
	*rounded = 0;
	const auto start = address & ~(page - 1);
	const auto lead  = address - start;
	if (len > UINT64_MAX - (page - 1) - lead) return "MUNMAP_GUEST_RANGE_OVERFLOW";
	const auto size = (lead + len + page - 1) & ~(page - 1);
	if (len == 0 || start < page || start > address_end || size > address_end - start) {
		*result = KERNEL_ERROR_EINVAL;
		return nullptr;
	}
	if (!Common::GuestMemory::Valid(start, size)) return "MUNMAP_GUEST_RANGE";
	if (!g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return "MUNMAP_GUEST_TABLE";
	g_virtual_ranges->QueryFragments(start, size, ranges);
	for (const auto& range: *ranges) {
		// A GPU-excluded reservation keeps the native answer (EACCES) on the reservation path.
		const bool reserved = range.type == VirtualRangeType::Reserved;
		const char* refusal = range.type == VirtualRangeType::Code || (range.protection & PROT_CPU_EXEC) ? "MUNMAP_GUEST_CODE"
		                      : !reserved && (range.gpu_excluded || (range.type != VirtualRangeType::Direct &&
		                                                             range.type != VirtualRangeType::Flexible)) ? "MUNMAP_GUEST_MAPPING_KIND"
		                                                                                                        : nullptr;
		if (refusal != nullptr) {
			std::fprintf(stderr, "%s address=%llx size=%llx range=%llx range_size=%llx type=%u prot=%x gpu_excluded=%u\n", refusal, (unsigned long long)address, (unsigned long long)size, (unsigned long long)range.start, (unsigned long long)range.size, unsigned(range.type), unsigned(range.protection), unsigned(range.gpu_excluded));
			return refusal;
		}
	}
	*rounded = size;
	return nullptr;
}

// Reservations and free holes unmap here; *live reports a span holding a committed view, which only UnmapLiveGuest removes.
const char* UnmapReservedGuest(uint64_t address, size_t len, int* result, bool* live) {
	*live = false;
	std::lock_guard lock(g_memory_operation_mutex);
	uint64_t rounded = 0;
	std::vector<VirtualRanges::Range> ranges;
	if (const char* error = UnmapGuestRanges(address, len, &rounded, &ranges, result)) return error;
	if (rounded == 0) return nullptr;
	*live = std::ranges::any_of(ranges, [](const auto& range) { return range.type != VirtualRangeType::Reserved; });
	if (!*live) {
		*result = KernelMunmap(address, len);
		return nullptr;
	}
	for (const auto& range: ranges) {
		if (range.type == VirtualRangeType::Reserved) continue;
		std::fprintf(stderr, "MUNMAP_GUEST_LIVE_FRAGMENT address=%llx size=%llx range=%llx range_size=%llx type=%u prot=%x offset=%llx\n", (unsigned long long)address, (unsigned long long)rounded, (unsigned long long)range.start, (unsigned long long)range.size, unsigned(range.type), unsigned(range.protection), (unsigned long long)range.offset);
	}
	// The free callback would run on the CP thread inside the GPU effect.
	return g_alloc_callback || g_free_callback ? "MUNMAP_GUEST_CALLBACK" : nullptr;
}

// Every tracker page the GPU may cache in the span's committed views, plus each page of another Direct view of the same bytes,
// ordered by physical page: the caller reads their GPU-written bytes back and drops them from the caches before the unmap.
// The address is page aligned here and in UnmapLiveGuest.
const char* UnmapLiveGuestViews(uint64_t address, size_t len, std::vector<AgcSetFlipView>& views) {
	views.clear();
	std::lock_guard lock(g_memory_operation_mutex);
	uint64_t rounded = 0;
	int result = 0;
	std::vector<VirtualRanges::Range> ranges;
	if (const char* error = UnmapGuestRanges(address, len, &rounded, &ranges, &result)) return error;
	if (rounded == 0) return "MUNMAP_GUEST_RANGE";
	constexpr uint64_t page = Graphics::TRACKER_PAGE_SIZE;
	const auto refuse = [&](const char* reason, uint64_t at, uint64_t size, uint64_t physical) {
		std::fprintf(stderr, "%s address=%llx size=%llx page=%llx page_size=%llx physical=%llx\n", reason, (unsigned long long)address, (unsigned long long)rounded, (unsigned long long)at, (unsigned long long)size, (unsigned long long)physical);
		return reason;
	};
	for (const auto& range: ranges) {
		if (range.type == VirtualRangeType::Reserved || !IsGpuAddressRange(range.start, range.size)) continue;
		if (range.start % page || range.size % page) return refuse("MUNMAP_GUEST_VIEW_GEOMETRY", range.start, range.size, range.offset);
		const bool direct = range.type == VirtualRangeType::Direct;
		for (uint64_t at = range.start; at < range.start + range.size; at += page) {
			const uint64_t physical = direct ? range.offset + (at - range.start) : UINT64_MAX;
			views.push_back({at, page, physical});
			if (!direct) continue;
			bool consistent = false;
			for (const auto& alias: g_physical_memory->FindMappings(physical, page, &consistent)) {
				if (alias.start - address < rounded) continue;
				if (alias.start % page || alias.size != page || alias.offset != physical) return refuse("MUNMAP_GUEST_ALIAS_GEOMETRY", alias.start, alias.size, alias.offset);
				if (!alias.gpu_excluded && IsGpuAddressRange(alias.start, page)) views.push_back({alias.start, page, physical});
			}
			if (!consistent) return refuse("MUNMAP_GUEST_VIEWS_INCONSISTENT", at, page, physical);
		}
	}
	std::ranges::sort(views, [](const auto& a, const auto& b) { return a.physical < b.physical || (a.physical == b.physical && a.address < b.address); });
	views.erase(std::unique(views.begin(), views.end()), views.end());
	return nullptr;
}

// The caller holds the GPU code authority on the drained CP thread and has prepared the span's views (PrepareUnmapGuestViews).
const char* UnmapLiveGuest(uint64_t address, size_t len, int* result) {
	std::lock_guard lock(g_memory_operation_mutex);
	uint64_t rounded = 0;
	std::vector<VirtualRanges::Range> ranges;
	if (const char* error = UnmapGuestRanges(address, len, &rounded, &ranges, result)) return error;
	if (rounded == 0) return "MUNMAP_GUEST_RANGE";
	if (g_alloc_callback || g_free_callback) return "MUNMAP_GUEST_CALLBACK";
	// Retried by the caller, which traces the final refusal with the span.
	if (DirectPm4UnmapBusy(address, rounded)) return "MUNMAP_GUEST_PM4_LIVE";
	*result = KernelMunmap(address, rounded);
	return *result == KERNEL_ERROR_EBUSY ? "MUNMAP_GUEST_CPU_LEASE" : nullptr;
}
#endif

// A fixed map of exactly the live direct range (same offset, protection and type, still a view of
// the backing at that offset) changes nothing: skip the teardown and rebuild and its fault window.
static bool FixedMapMatchesExistingRange(uint64_t vaddr, uint64_t size, int64_t phys_offset,
                                         int prot, int type) {
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges->QuerySpan(vaddr, size, &ranges) || ranges.size() != 1) {
		return false;
	}
	const auto& r              = ranges.front();
	uint64_t    backing_offset = 0;
	return r.type == VirtualRangeType::Direct && r.start == vaddr && r.size == size &&
	       r.offset == static_cast<uint64_t>(phys_offset) && r.protection == prot &&
	       (type == -1 || r.memory_type == type) &&
	       g_guest_address_space->BackingOffsetOf(vaddr, size, &backing_offset) &&
	       backing_offset == static_cast<uint64_t>(phys_offset);
}

struct ReservedDirectPublication {
 bool (*publish)(uint64_t,void*);
 void* context;
 const char* refusal=nullptr;
};

// The ABI entry points and batch operations hold g_memory_operation_mutex.
static int MapDirectMemory(void** addr, size_t len, int prot, int flags,
                           int64_t direct_memory_start, size_t alignment, const char* name,
                           int type = -1, ReservedDirectPublication* reserved = nullptr) {
	if (addr == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	constexpr uint64_t PAGE_SIZE              = 0x4000;
	constexpr int      GUEST_MAP_FIXED        = 0x10;
	constexpr int      GUEST_MAP_NO_OVERWRITE = 0x80;

	if (len == 0 || (len & (PAGE_SIZE - 1u)) != 0 || direct_memory_start < 0 ||
	    (static_cast<uint64_t>(direct_memory_start) & (PAGE_SIZE - 1u)) != 0 ||
	    (alignment != 0 && (alignment & (alignment - 1u)) != 0 &&
	     (alignment & (PAGE_SIZE - 1u)) != 0)) {
		return KERNEL_ERROR_EINVAL;
	}
	if ((prot & PROT_CPU_EXEC) != 0) {
		return KERNEL_ERROR_EACCES;
	}

	bool fixed        = ((flags & GUEST_MAP_FIXED) != 0);
	bool no_overwrite = ((flags & GUEST_MAP_NO_OVERWRITE) != 0);

	VirtualMemory::Mode mode     = VirtualMemory::Mode::NoAccess;

	if (!DecodeMemoryProtection(prot, &mode)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (!g_physical_memory->CanMapDirect(static_cast<uint64_t>(direct_memory_start), len)) {
		return KERNEL_ERROR_ENOMEM;
	}

	auto                              in_addr        = reinterpret_cast<uint64_t>(*addr);
	uint64_t                          out_addr       = 0;
	bool                              replace_target = false;
	auto                              replaced_type  = VirtualRangeType::Reserved;
	auto                              shared_failure = GuestBackingStore::FailureReason::None;
	std::vector<VirtualRanges::Range> replaced;
	if(reserved) {
  const uint64_t physical=static_cast<uint64_t>(direct_memory_start);
  PhysicalMemory::AllocatedBlock block{};
  g_physical_memory->Find(physical,&block);
  if(!g_guest_address_space->MapBacking(in_addr,len,physical,mode,&shared_failure)) return KERNEL_ERROR_ENOMEM;
  if(!reserved->publish(in_addr,reserved->context)) {
   EXIT_IF(!g_guest_address_space->UnmapBacking(in_addr,len));
   reserved->refusal="BOOT_DIRECT_RESERVED_OUTPUT_COPY";
   return KERNEL_ERROR_EFAULT;
  }
  if(!g_physical_memory->Map(in_addr,physical,len)) {
   EXIT_IF(!g_guest_address_space->UnmapBacking(in_addr,len));
   reserved->refusal="BOOT_DIRECT_RESERVED_PHYSICAL_PUBLISH";
   return KERNEL_ERROR_EBUSY;
  }
  if(!g_virtual_ranges->ReplaceSpan(in_addr,len,VirtualRangeType::Reserved,physical,prot,block.memory_type,VirtualRangeType::Direct,name)) {
   EXIT_IF(!g_physical_memory->Unmap(in_addr,len));
   EXIT_IF(!g_guest_address_space->UnmapBacking(in_addr,len));
   reserved->refusal="BOOT_DIRECT_RESERVED_VM_PUBLISH";
   return KERNEL_ERROR_EBUSY;
  }
  MapGpuRange(in_addr,len);
  return OK;
 }
	DirectCpuMutation mutation;
	if (!fixed && !mutation.Begin(0,0,static_cast<uint64_t>(direct_memory_start),len)) return KERNEL_ERROR_EBUSY;
	// Direct mappings must remain views of the single backing object. Anonymous fallbacks break
	// aliasing and lose direct-memory contents when a range is unmapped and mapped again.
	auto map_shared_fixed = [&](uint64_t target_addr) -> bool {
		return g_guest_address_space->MapBacking(target_addr, len, direct_memory_start, mode,
		                                         &shared_failure);
	};
	// Guest threads may use a mapping that MAP_FIXED replaces: until the new one is in place,
	// their faults wait and are retried (WaitBackingRemap).
	std::optional<TransientUnmapWindows::Scope> replacing;

	if (fixed) {
		if (in_addr == 0 || (in_addr & (PAGE_SIZE - 1u)) != 0 ||
		    (alignment != 0 && in_addr % alignment != 0)) {
			return KERNEL_ERROR_EINVAL;
		}
		in_addr = RelocateFixedIdentity(in_addr, len, alignment != 0 ? alignment : PAGE_SIZE);
		if (no_overwrite && g_virtual_ranges->HasOverlap(in_addr, len)) {
			return KERNEL_ERROR_ENOMEM;
		}

		if (FixedMapMatchesExistingRange(in_addr, len, direct_memory_start, prot, type)) {
			*addr = reinterpret_cast<void*>(in_addr);
			return OK;
		}

		if (DirectPm4UnmapBusy(in_addr,len) || !mutation.Begin(in_addr,len,static_cast<uint64_t>(direct_memory_start),len)) return KERNEL_ERROR_EBUSY;
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
		if (g_virtual_ranges->QuerySpan(in_addr, len, &replaced) &&
		    std::all_of(replaced.begin(), replaced.end(),
		                [](const auto& range) { return range.type == VirtualRangeType::Direct; })) {
			UnmapGpuRange(in_addr, len);
			for (const auto& old: replaced) {
				EXIT_IF(!g_physical_memory->Unmap(old.start, old.size));
			}
			// Keep the old view accessible until mmap atomically replaces it. In particular,
			// do not publish a temporary reserved/PROT_NONE range between two direct views.
			EXIT_IF(!map_shared_fixed(in_addr));
			replaced_type  = VirtualRangeType::Direct;
			replace_target = true;
			out_addr       = in_addr;
		} else
#endif
		{
			// A PRT reservation keeps its type until the direct view replaces it.
			if (IsReservedSpan(in_addr, len, VirtualRangeType::Prt)) {
				replaced_type = VirtualRangeType::Prt;
			} else if (!IsReservedSpan(in_addr, len)) {
				replacing.emplace(in_addr, in_addr + len);
				const int result = ReplaceFixedRangeWithReserved(in_addr, len);
				if (result != OK) {
					return result;
				}
			}
			UnmapGpuRange(in_addr, len, FreshGpuUnmapOrigin(), replaced_type != VirtualRangeType::Prt);
			replace_target = true;
			if (map_shared_fixed(in_addr)) {
				out_addr = in_addr;
			}
		}
	} else {
		constexpr size_t DEFAULT_ALIGNMENT = 0x4000;
		alignment                          = (alignment != 0 ? alignment : DEFAULT_ALIGNMENT);
		if (in_addr != 0 && IsReservedSpan(in_addr, len)) {
			UnmapGpuRange(in_addr, len, FreshGpuUnmapOrigin());
			replace_target = true;
			if (map_shared_fixed(in_addr)) {
				out_addr = in_addr;
			}
		}
		if (!replace_target) {
			out_addr = FindGuestFreeRange(in_addr, len, alignment);
			if (out_addr != 0) {
				UnmapGpuRange(out_addr, len, FreshGpuUnmapOrigin());
				if (!map_shared_fixed(out_addr)) {
					out_addr = 0;
				}
			}
		}
	}

	*addr = reinterpret_cast<void*>(out_addr);

	LOGF("\t in_addr  = 0x%016" PRIx64 "\n"
	     "\t out_addr = 0x%016" PRIx64 "\n"
	     "\t dmem     = 0x%016" PRIx64 "\n"
	     "\t size     = 0x%016" PRIx64 "\n"
	     "\t mode     = %s\n"
	     "\t flags    = 0x%08" PRIx32 "\n"
	     "\t align    = 0x%016" PRIx64 "\n"
	     "\t reason   = %s\n",
	     in_addr, out_addr, static_cast<uint64_t>(direct_memory_start), len,
	     magic_enum::enum_name(mode), static_cast<uint32_t>(flags), alignment,
	     GuestBackingStore::GetFailureReasonName(shared_failure));

	if (out_addr == 0) {
		return KERNEL_ERROR_ENOMEM;
	}

	PhysicalMemory::AllocatedBlock mapped_block {};
	g_physical_memory->Find(direct_memory_start, &mapped_block);
	const int memory_type = type == -1 ? mapped_block.memory_type : type;
	// CanMapDirect and the target were validated under this lock.
	EXIT_IF(!g_physical_memory->Map(out_addr, direct_memory_start, len));
	const bool published =
	    replace_target
	        ? g_virtual_ranges->ReplaceSpan(out_addr, len, replaced_type, direct_memory_start, prot,
	                                        memory_type, VirtualRangeType::Direct, name)
	        : g_virtual_ranges->Add(out_addr, len, direct_memory_start, prot, memory_type,
	                                VirtualRangeType::Direct, name);
	EXIT_IF(!published);

	MapGpuRange(out_addr, len);

	if (g_alloc_callback != nullptr) {
		g_alloc_callback(out_addr, len);
	}
	// The replaced views stay accessible until here, so their callbacks follow the new one.
	if (g_free_callback != nullptr && replaced_type == VirtualRangeType::Direct) {
		for (const auto& old: replaced) {
			g_free_callback(old.start, old.size);
		}
	}

	LOGF_COLOR(Log::Color::Green, "\t [Ok]\n");

	return OK;
}

const char* MapReservedDirectMemory(uint64_t target,size_t len,int prot,int flags,int64_t physical,size_t alignment,const char* (*prepare)(char*,void*),bool (*publish)(uint64_t,void*),void* context,int* result) {
 std::lock_guard operation(g_memory_operation_mutex);
 constexpr uint64_t page=0x4000;
 constexpr const char* refused="BOOT_DIRECT_RESERVED_REQUIRED";
 if(!prepare || !publish || !g_virtual_ranges || !g_guest_address_space || !g_physical_memory || g_direct_cpu_transaction ||
    (flags&0x90)!=0x10 || !target || target%page || !len || len%page || physical<0 || uint64_t(physical)%page ||
    (alignment && (target%alignment || ((alignment&(alignment-1)) && alignment%page))) ||
    !Common::GuestMemory::Valid(target,len) || !IsReservedSpan(target,len) || !g_guest_address_space->ContainsFree(target,len) || g_alloc_callback) return refused;
 bool aliases_consistent=false;
 if(!g_physical_memory->FindMappings(uint64_t(physical),len,&aliases_consistent).empty() || !aliases_consistent) return refused;
 DirectCpuMutation reservation(true);
 if(!reservation.Begin(target,len,uint64_t(physical),len,false)) return refused;
 char name[KERNEL_MAXIMUM_NAME_LENGTH]{};
 if(const char* error=prepare(name,context)) return error;
 ReservedDirectPublication transaction{publish,context};
 void* local=reinterpret_cast<void*>(target);
 *result=MapDirectMemory(&local,len,prot,flags,physical,alignment,name,-1,&transaction);
 return transaction.refusal;
}

int KYTY_SYSV_ABI KernelMapDirectMemory(void** addr, size_t len, int prot, int flags,
                                        int64_t direct_memory_start, size_t alignment) {
	PRINT_NAME();
	MEM_CALLER("map_direct", len, len, static_cast<uint64_t>(direct_memory_start),
	           static_cast<uint64_t>(flags));
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return MapDirectMemory(addr, len, prot, flags, direct_memory_start, alignment, "");
}

int KYTY_SYSV_ABI KernelMapDirectMemory2(void** addr, size_t len, int type, int prot, int flags,
                                         int64_t direct_memory_start, size_t alignment) {
	PRINT_NAME();
	MEM_CALLER("map_direct2", len, len, static_cast<uint64_t>(direct_memory_start),
	           static_cast<uint64_t>(flags));
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return MapDirectMemory(addr, len, prot, flags, direct_memory_start, alignment, "", type);
}

int MapAutomaticMemory(uint64_t vaddr, size_t size, int type, int prot, bool require_prt) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	constexpr uint64_t                    page_size = 0x4000;
	if (!IsAmmMemoryRange(vaddr, size)) return KERNEL_ERROR_EINVAL;
	if (DirectPm4UnmapBusy(vaddr,size)) return KERNEL_ERROR_EBUSY;
	DirectCpuMutation mutation;
	if (!mutation.Begin(vaddr,size)) return KERNEL_ERROR_EBUSY;

	VirtualMemory::Mode mode = VirtualMemory::Mode::NoAccess;
	if (!DecodeMemoryProtection(prot, &mode)) {
		return KERNEL_ERROR_EINVAL;
	}
	if ((prot & PROT_CPU_EXEC) != 0) {
		return KERNEL_ERROR_EACCES;
	}
	if (require_prt && !IsReservedSpan(vaddr, size, VirtualRangeType::Prt)) {
		return KERNEL_ERROR_EACCES;
	}
	PhysicalMemory::PhysicalRanges ranges;
	if (!g_physical_memory->ReserveAutomatic(size, &ranges)) {
		return require_prt ? AMM_ERROR_OUT_OF_PA_PAGES : KERNEL_ERROR_EAGAIN;
	}
	const int result = require_prt ? OK : ReplaceFixedRangeWithReserved(vaddr, size);
	if (result != OK) {
		g_physical_memory->RestoreAutomatic(ranges);
		return result;
	}
	// The pieces map into the validated reservation.
	uint64_t mapped = 0;
	for (const auto& [offset, length]: ranges) {
		void* address = reinterpret_cast<void*>(vaddr + mapped);
		EXIT_IF(MapDirectMemory(&address, length, prot, 0x10, static_cast<int64_t>(offset),
		                        page_size, "", type) != OK);
		mapped += length;
	}
	return OK;
}

// Moves a mapped range onto PRT addresses; the pages keep their memory type.
int RemapIntoPrtMemory(uint64_t prt_vaddr, uint64_t old_vaddr, size_t size, int prot) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	if (!IsAmmMemoryRange(prt_vaddr, size) || !IsAmmMemoryRange(old_vaddr, size)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (!IsReservedSpan(prt_vaddr, size, VirtualRangeType::Prt)) {
		return KERNEL_ERROR_EACCES;
	}
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges->QuerySpan(old_vaddr, size, &ranges) ||
	    std::any_of(ranges.begin(), ranges.end(),
	                [](const auto& range) { return range.type != VirtualRangeType::Direct; })) {
		return AMM_ERROR_REGION_NOT_FULLY_MAPPED;
	}
	// Identity view: the old view goes away, as an unmap; in-place PM4 there refuses. The nested maps join this mutation.
	std::optional<DirectCpuMutation> mutation;
	if (IdentityPm4Guard() && (DirectPm4UnmapBusy(old_vaddr,size) || !mutation.emplace().Begin(old_vaddr,size))) return KERNEL_ERROR_EBUSY;
	// The new mapping references the pages before the old one releases them.
	for (const auto& range: ranges) {
		void* address = reinterpret_cast<void*>(prt_vaddr + (range.start - old_vaddr));
		EXIT_IF(MapDirectMemory(&address, range.size, prot, 0x10,
		                        static_cast<int64_t>(range.offset), PRT_PAGE_SIZE, "",
		                        range.memory_type) != OK);
	}
	UnmapGpuRanges(ranges);
	for (const auto& range: ranges) {
		UnmapMemoryOwner(range);
	}
	return OK;
}

int KYTY_SYSV_ABI KernelWriteRemapIntoPrtCommand(uint32_t* record, uint64_t prt_vaddr,
                                                 uint64_t old_vaddr, uint64_t size, int prot,
                                                 int prot_mask, uint64_t* record_size) {
	PRINT_NAME();
	if (!IsAmmMemoryRange(prt_vaddr, size) || !IsAmmMemoryRange(old_vaddr, size) ||
	    (prot & ~0x3f7) != 0 || prot_mask != 0x3f3) {
		return KERNEL_ERROR_EINVAL;
	}
	if (record != nullptr) {
		record[0] = 0x8327u | static_cast<uint32_t>(prot) << 12;
		record[1] = static_cast<uint32_t>(prt_vaddr >> 14);
		record[2] = static_cast<uint32_t>(old_vaddr >> 14);
		record[3] = static_cast<uint32_t>(size >> 14 << 5 | (old_vaddr >> 46 & 3) << 2 |
		                                  (prt_vaddr >> 46 & 3));
	}
	if (record_size != nullptr) {
		*record_size = 16;
	}
	return OK;
}

int KYTY_SYSV_ABI KernelWriteUnmapToPrtCommand(uint32_t* record, uint64_t vaddr, uint64_t size,
                                               uint64_t* record_size) {
	PRINT_NAME();
	if (!IsAmmMemoryRange(vaddr, size)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (record != nullptr) {
		record[0] = 0x228u;
		record[1] = static_cast<uint32_t>(vaddr >> 14);
		record[2] = static_cast<uint32_t>(size >> 14 << 5 | (vaddr >> 46 & 3));
	}
	if (record_size != nullptr) {
		*record_size = 12;
	}
	return OK;
}

int KYTY_SYSV_ABI KernelMapNamedDirectMemory(void** addr, size_t len, int prot, int flags,
                                             int64_t direct_memory_start, size_t alignment,
                                             const char* name) {
	PRINT_NAME();
	MEM_CALLER("map_named_direct", len, len, static_cast<uint64_t>(direct_memory_start),
	           static_cast<uint64_t>(flags));

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t name = %s\n", name != nullptr ? name : "(null)");

	if (name == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (std::strlen(name) >= KERNEL_MAXIMUM_NAME_LENGTH) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	return MapDirectMemory(addr, len, prot, flags, direct_memory_start, alignment, name);
}

int KYTY_SYSV_ABI KernelIsAddressSanitizerEnabled() {
	PRINT_NAME();

	return 0;
}

// The last ranges a thread's protection queries found. g_vma_generation is bumped under the range lock before every range
// edit, so while it still equals a slot's generation the map holds that range unchanged and a locked query would return it
// too. Four ways, as the range lookup memo: an interval across two ranges, or alternating stack and heap pointers.
struct QueryProtectionMemo {
	struct Slot { uint64_t generation=0,start=0,end=0; int protection=0; };
	Slot     slots[4];
	uint32_t next=0;
};
static thread_local QueryProtectionMemo t_query_protection;

int KYTY_SYSV_ABI KernelQueryMemoryProtection(void* addr, void** start, void** end, int* prot) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(addr == nullptr);

	const auto address    = reinterpret_cast<uint64_t>(addr);
	auto&      memo       = t_query_protection;
	const auto current    = g_vma_generation.load(std::memory_order_acquire);
	const auto* hit       = static_cast<const QueryProtectionMemo::Slot*>(nullptr);
	for (const auto& slot: memo.slots) {
		if (slot.generation == current && address >= slot.start && address < slot.end) hit = &slot;
	}
	VirtualRanges::Range range {};
	if (hit != nullptr) {
		range.start      = hit->start;
		range.size       = hit->end - hit->start;
		range.protection = hit->protection;
		if (OperationProf()) [[unlikely]] g_query_memo_hits.fetch_add(1, std::memory_order_relaxed);
	} else {
		if (OperationProf()) [[unlikely]] g_query_memo_misses.fetch_add(1, std::memory_order_relaxed);
		// Shared: excludes the exclusive transactions as before, so the memo never holds a range of another thread's
		// unfinished transaction.
		OperationReadLock memory_operation_lock(g_memory_operation_mutex);
		const auto generation = g_vma_generation.load(std::memory_order_acquire);
		if (!g_virtual_ranges->Query(address, 0, &range)) {
			return KERNEL_ERROR_EACCES;
		}
		// An edit that started during the query leaves no memo.
		if (generation == g_vma_generation.load(std::memory_order_acquire)) {
			memo.slots[memo.next++ % 4] = {generation, range.start, range.start + range.size, range.protection};
		}
	}

	if (start != nullptr) {
		*start = reinterpret_cast<void*>(range.start);
	}
	if (end != nullptr) {
		*end = reinterpret_cast<void*>(range.start + range.size);
	}
	if (prot != nullptr) {
		*prot = range.protection;
	}

	return OK;
}

// Validation precedes the first unmap; failing after it is an emulator fault.
static int ReplaceFixedRangeWithReserved(uint64_t start, uint64_t size, VirtualRangeType type) {
	if (DirectPm4UnmapBusy(start,size)) return KERNEL_ERROR_EBUSY;
	DirectCpuMutation mutation;
	if (!mutation.Begin(start,size)) return KERNEL_ERROR_EBUSY;
	std::vector<VirtualRanges::Range> ranges;
	g_virtual_ranges->QueryFragments(start, size, &ranges);
	if (Common::GuestMemory::guest_identity && !g_guest_address_space->Owns(start, size)) {
		// guest_identity: a fixed guest address outside the reserved window (dyld shared region, host mappings) is refused.
		static std::atomic<int> named {0};
		if (named.fetch_add(1, std::memory_order_relaxed) < 32) {
			std::fprintf(stderr, "GUEST_IDENTITY_REFUSED reason=fixed_outside_window addr=0x%" PRIx64 " size=0x%" PRIx64 "\n", start, size);
		}
		return KERNEL_ERROR_EINVAL;
	}
	if (!g_guest_address_space->Owns(start, size) ||
	    std::any_of(ranges.begin(), ranges.end(), [](const auto& range) {
		    return range.type == VirtualRangeType::Pooled || range.type == VirtualRangeType::JsonProjection || range.gpu_excluded;
	    })) {
		return KERNEL_ERROR_EINVAL;
	}
	UnmapGpuRanges(ranges);
	for (const auto& range: ranges) {
		UnmapMemoryOwner(range);
	}
	EXIT_IF(!g_virtual_ranges->Add(start, size, 0, 0, 0, type, "anon"));
	return OK;
}

bool FixedReserveReplacesGuest(uint64_t address,uint64_t size,int flags,uint64_t alignment) {
 constexpr uint64_t page=0x4000;
 constexpr int fixed=0x10,no_overwrite=0x80;
 std::lock_guard operation(g_memory_operation_mutex);
 return (flags&(fixed|no_overwrite))==fixed && address && size && !(address%page) && !(size%page) && size<=Common::GuestMemory::Domain &&
     !(alignment && (alignment&(alignment-1)) && alignment%page) && Common::GuestMemory::Valid(address,size) && g_virtual_ranges && g_virtual_ranges->HasOverlap(address,size);
}

// The caller excludes guest writers and protected ranges and has drained the GPU work; every refusal precedes the first unmap.
const char* ReplaceFixedRangeWithReservedGuest(uint64_t address,uint64_t size,int* result) {
 std::lock_guard operation(g_memory_operation_mutex);
 if(!g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return "RESERVE_FIXED_TABLE";
 if(g_alloc_callback || g_free_callback) return "RESERVE_FIXED_CALLBACK";
 std::vector<VirtualRanges::Range> ranges;
 g_virtual_ranges->QueryFragments(address,size,&ranges);
 for(const auto& range:ranges) {
  if(range.type==VirtualRangeType::Reserved) continue;
  if(range.type!=VirtualRangeType::Direct || (range.protection&PROT_CPU_EXEC) || range.gpu_excluded) {
   std::fprintf(stderr,"RESERVE_FIXED_MAPPING_KIND address=%llx size=%llx type=%u prot=%x\n",(unsigned long long)range.start,(unsigned long long)range.size,unsigned(range.type),unsigned(range.protection));
   return "RESERVE_FIXED_MAPPING_KIND";
  }
  bool consistent=false;
  const auto views=g_physical_memory->FindMappings(range.offset,range.size,&consistent);
  if(!consistent) return "RESERVE_FIXED_VIEWS_INCONSISTENT";
  for(const auto& view:views) if(view.start<address || view.start>=address+size || view.size>address+size-view.start) {
   std::fprintf(stderr,"RESERVE_FIXED_LIVE_ALIAS address=%llx size=%llx views=%zu alias=%llx alias_size=%llx prot=%x\n",(unsigned long long)range.start,(unsigned long long)range.size,views.size(),(unsigned long long)view.start,(unsigned long long)view.size,unsigned(view.protection));
   return "RESERVE_FIXED_LIVE_ALIAS";
  }
 }
 if(DirectPm4UnmapBusy(address,size)) return "RESERVE_FIXED_PM4_BUSY";
 *result=ReplaceFixedRangeWithReserved(address,size);
 return *result==KERNEL_ERROR_EBUSY ? "RESERVE_FIXED_CPU_LEASE" : nullptr;
}

const char* ReserveFreeVirtualRange(uint64_t hint,uint64_t size,int flags,uint64_t alignment,bool (*publish)(uint64_t,void*),void* context,int* result) {
 std::lock_guard operation(g_memory_operation_mutex);
 constexpr uint64_t page=0x4000;
 const bool fixed=(flags&0x10)!=0;
 *result=KERNEL_ERROR_EINVAL;
 if(!publish || !size || size%page || size>Common::GuestMemory::Domain ||
    (alignment && (alignment&(alignment-1)) && alignment%page) ||
    (fixed && (!hint || hint%page || !Common::GuestMemory::Valid(hint,size)))) return nullptr; // FIXED outside the domain: never moved in
 *result=KERNEL_ERROR_ENOMEM;
 if(!g_virtual_ranges || !g_guest_address_space) return nullptr;
 const auto address=fixed ? RelocateFixedIdentity(hint,size,alignment ? alignment : page) : FindGuestFreeRange(hint,size,alignment ? alignment : page);
 if(!Common::GuestMemory::Valid(address,size) || !address || g_virtual_ranges->HasOverlap(address,size) ||
    !g_guest_address_space->ContainsFree(address,size)) return nullptr;
 DirectCpuMutation reservation(true);
 if(!reservation.Begin(address,size,0,0,false)) { *result=KERNEL_ERROR_EBUSY; return nullptr; }
 if(!g_virtual_ranges->Add(address,size,0,0,0,VirtualRangeType::Reserved,"anon",true)) { *result=KERNEL_ERROR_EBUSY; return nullptr; }
 if(!publish(address,context)) {
  return g_virtual_ranges->Remove(address,size) ? "BOOT_RESERVE_OUTPUT_COPY" : "BOOT_RESERVE_ROLLBACK_FAILED";
 }
 *result=OK;
 return nullptr;
}

int KYTY_SYSV_ABI KernelReserveVirtualRange(void** addr, size_t len, int flags, size_t alignment) {
	PRINT_NAME();
	MEM_CALLER("reserve_virtual", len, len, static_cast<uint64_t>(flags), alignment);

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	auto in_addr = (addr != nullptr ? reinterpret_cast<uint64_t>(*addr) : 0);

	LOGF("\t in_addr   = 0x%016" PRIx64 "\n"
	     "\t len       = 0x%016" PRIx64 "\n"
	     "\t flags     = 0x%08" PRIx32 "\n"
	     "\t alignment = 0x%016" PRIx64 "\n",
	     in_addr, len, flags, alignment);

	constexpr size_t PAGE_SIZE              = 0x4000;
	constexpr int    GUEST_MAP_FIXED        = 0x10;
	constexpr int    GUEST_MAP_NO_OVERWRITE = 0x80;

	if (addr == nullptr || len == 0 || (len & (PAGE_SIZE - 1)) != 0) {
		return KERNEL_ERROR_EINVAL;
	}
	if (alignment != 0 && (alignment & (alignment - 1)) != 0 &&
	    (alignment & (PAGE_SIZE - 1)) != 0) {
		return KERNEL_ERROR_EINVAL;
	}

	uint64_t out_addr            = 0;
	bool     range_already_added = false;
	if ((flags & GUEST_MAP_FIXED) != 0) {
		if (in_addr == 0 || (in_addr & (PAGE_SIZE - 1)) != 0) {
			return KERNEL_ERROR_EINVAL;
		}
		in_addr = RelocateFixedIdentity(in_addr, len, alignment != 0 ? alignment : PAGE_SIZE);
		if ((flags & GUEST_MAP_NO_OVERWRITE) != 0 && g_virtual_ranges->HasOverlap(in_addr, len)) {
			return KERNEL_ERROR_ENOMEM;
		}
		const int result = ReplaceFixedRangeWithReserved(in_addr, len);
		if (result != OK) {
			return result;
		}
		out_addr            = in_addr;
		range_already_added = true;
	} else {
		alignment = (alignment != 0 ? alignment : PAGE_SIZE);
		out_addr  = FindGuestFreeRange(in_addr, len, alignment);
		if (out_addr != 0) {
			UnmapGpuRange(out_addr, len, FreshGpuUnmapOrigin());
		}
	}

	if (out_addr == 0) {
		return KERNEL_ERROR_ENOMEM;
	}

	if (!range_already_added &&
	    !g_virtual_ranges->Add(out_addr, len, 0, 0, 0, VirtualRangeType::Reserved, "anon")) {
		return KERNEL_ERROR_EBUSY;
	}

	*addr = reinterpret_cast<void*>(out_addr);

	LOGF("\t out_addr  = 0x%016" PRIx64 "\n", out_addr);

	return OK;
}

bool GuestAddressOwnedNoLock(uint64_t vaddr) noexcept {
	return g_guest_address_space != nullptr && g_guest_address_space->OwnsUnlocked(vaddr, 1);
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
void TestSetGpuRangeCallback(void (*callback)(bool, uint64_t, size_t)) {
	g_test_gpu_range = callback;
}

void TestBeforeNextGuestReserve(callback_func_t callback) {
	g_test_before_guest_reserve = callback;
}

void TestBeforeNextBackingMap(callback_func_t callback) {
	g_test_before_backing_map = callback;
}

void TestSetBackingReadCallback(callback_func_t callback) {
	g_test_backing_read = callback;
}

void TestSetSparseCopyCacheMode(int mode) {
	g_test_sparse_copy_cache_mode = mode;
}

void TestSetVmaMemoMode(int mode) {
	g_test_vma_memo_mode = mode;
}

uint64_t TestVmaMemoHits() {
	return g_test_vma_memo_hits;
}

bool TestPlaceholderRangeIsFree(uint64_t vaddr, uint64_t size) {
	return g_guest_address_space->ContainsFree(vaddr, size);
}

bool TestGuestAddressRangeIsOwned(uint64_t vaddr, uint64_t size) {
	return g_guest_address_space->Owns(vaddr, size);
}

bool TestGuestBackingOutsideAddressSpace() {
	return !g_guest_address_space->OverlapsOwned(g_guest_address_space->GetBackingBase(),
	                                             g_guest_address_space->GetBackingSize());
}

uint64_t TestGuestFreeRangeVisits() {
	return g_test_free_range_visits.load(std::memory_order_relaxed);
}

uint64_t TestDirectMappingCount() {
	std::lock_guard lock(g_memory_operation_mutex);
	return g_physical_memory->GetMappings().size();
}

uint64_t TestFlexibleMappingCount() {
	std::lock_guard lock(g_memory_operation_mutex);
	return g_flexible_memory->GetMappings().size();
}

uint64_t TestFlexibleBackingHighWater() {
	std::lock_guard lock(g_memory_operation_mutex);
	return g_flexible_memory->TestBackingHighWater();
}

uint64_t TestBackingBytesZeroed() {
	std::lock_guard lock(g_memory_operation_mutex);
	return g_test_backing_bytes_zeroed;
}

uint64_t TestGuestBackingSize() {
	return g_guest_address_space->GetBackingSize();
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
bool TestWindowsBackingViewModes() {
	constexpr uint64_t size = 0x10000;
	GuestBackingStore backing(size);
	void* placeholder = VirtualAlloc2(GetCurrentProcess(), nullptr, size,
	                                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
	                                  nullptr, 0);
	if (placeholder == nullptr) {
		return false;
	}
	const auto address = reinterpret_cast<uint64_t>(placeholder);
	bool valid = true;
	for (auto [mode, protection]: std::array {
	         std::pair {VirtualMemory::Mode::NoAccess, DWORD {PAGE_NOACCESS}},
	         std::pair {VirtualMemory::Mode::Read, DWORD {PAGE_READONLY}},
	         std::pair {VirtualMemory::Mode::ReadWrite, DWORD {PAGE_READWRITE}},
	         std::pair {VirtualMemory::Mode::ExecuteReadWrite, DWORD {PAGE_EXECUTE_READWRITE}}}) {
		if (!backing.MapFixed(address, size, 0, mode)) {
			valid = false;
			break;
		}
		MEMORY_BASIC_INFORMATION info {};
		valid = VirtualQuery(placeholder, &info, sizeof(info)) != 0 &&
		        info.Type == MEM_MAPPED && info.Protect == protection && valid;
		EXIT_IF(!backing.Unmap(address, size));
	}
	return VirtualFree(placeholder, 0, MEM_RELEASE) != 0 && valid;
}
#endif

bool TestGuestFreeRangeBounds() {
	return GuestFreeRangeContains(0x10000, 0x20000, 0x18000, 0x4000) &&
	       !GuestFreeRangeContains(0x10000, 0x20000, 0x40000, 0x4000);
}
#endif

int KYTY_SYSV_ABI KernelVirtualQuery(const void* addr, int flags, VirtualQueryInfo* info,
                                     uint64_t info_size) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	auto vaddr = reinterpret_cast<uint64_t>(addr);

	LOGF("\t addr      = 0x%016" PRIx64 "\n"
	     "\t flags     = 0x%08" PRIx32 "\n"
	     "\t info_size = 0x%016" PRIx64 "\n",
	     vaddr, flags, info_size);

	if (info == nullptr || info_size != sizeof(VirtualQueryInfo) || (flags != 0 && flags != 1)) {
		return KERNEL_ERROR_EINVAL;
	}

	VirtualRanges::Range candidate {};
	if (!g_virtual_ranges->Query(vaddr, flags, &candidate)) {
		return KERNEL_ERROR_EACCES;
	}
	PhysicalMemory::AllocatedBlock block {};
	const bool automatic = candidate.type == VirtualRangeType::Direct &&
	                       IsAmmMemoryRange(candidate.start, candidate.size) &&
	                       g_physical_memory->Find(candidate.offset, &block) &&
	                       block.kind == PhysicalMemory::AllocationKind::Automatic;

	std::memset(info, 0, sizeof(VirtualQueryInfo));
	info->start        = candidate.start;
	info->end          = candidate.start + candidate.size;
	info->offset       = candidate.offset;
	info->protection   = candidate.protection;
	info->memory_type  = candidate.memory_type;
	info->is_flexible  = (candidate.type == VirtualRangeType::Flexible ? 1 : 0);
	info->is_direct    = (candidate.type == VirtualRangeType::Direct ? 1 : 0);
	info->is_stack     = (candidate.type == VirtualRangeType::Stack ? 1 : 0);
	info->is_pooled    = (IsPooledRangeType(candidate.type) ? 1 : 0);
	info->is_committed = (IsCommittedRangeType(candidate.type) ? 1 : 0);
	info->is_gpu_prt   = candidate.type == VirtualRangeType::Prt;
	info->amm_usage    = automatic;
	CopyVirtualRangeName(info->name, candidate.name);

	static std::atomic<uint32_t> log_count {0};
	if (log_count.fetch_add(1) < 64) {
		LOGF("\t start       = 0x%016" PRIx64 "\n"
		     "\t end         = 0x%016" PRIx64 "\n"
		     "\t offset      = 0x%016" PRIx64 "\n"
		     "\t protection  = 0x%08" PRIx32 "\n"
		     "\t memory_type = %d\n"
		     "\t flexible    = %d\n"
		     "\t direct      = %d\n"
		     "\t name        = %s\n",
		     static_cast<uint64_t>(info->start), static_cast<uint64_t>(info->end), info->offset,
		     info->protection, info->memory_type, static_cast<int>(info->is_flexible),
		     static_cast<int>(info->is_direct), info->name);
	}

	return OK;
}

int KYTY_SYSV_ABI KernelIsStack(void* addr, void** start, void** end) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	auto vaddr = reinterpret_cast<uint64_t>(addr);

	LOGF("\t addr = 0x%016" PRIx64 "\n", vaddr);

	VirtualRanges::Range candidate {};
	if (!g_virtual_ranges->Query(vaddr, 0, &candidate)) {
		return KERNEL_ERROR_EACCES;
	}

	uint64_t stack_start = 0;
	uint64_t stack_end   = 0;
	if (candidate.type == VirtualRangeType::Stack) {
		stack_start = candidate.start;
		stack_end   = candidate.start + candidate.size;
	}

	if (start != nullptr) {
		*start = reinterpret_cast<void*>(stack_start);
	}

	if (end != nullptr) {
		*end = reinterpret_cast<void*>(stack_end);
	}

	LOGF("\t start = 0x%016" PRIx64 "\n"
	     "\t end   = 0x%016" PRIx64 "\n",
	     stack_start, stack_end);

	return OK;
}

int KYTY_SYSV_ABI KernelAvailableFlexibleMemorySize(size_t* size) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	if (size == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	*size = g_flexible_memory->Available();

	LOGF("\t *size = 0x%016" PRIx64 "\n", *size);

	return OK;
}

int KYTY_SYSV_ABI KernelConfiguredFlexibleMemorySize(size_t* size) {
	PRINT_NAME();

	if (size == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	*size = FlexibleMemory::Size();

	LOGF("\t *size = 0x%016" PRIx64 "\n", *size);

	return OK;
}

static int ProgramProtection(VirtualMemory::Mode mode) {
	const auto protection = static_cast<int>(mode);
	if ((protection & ~(PROT_CPU_READ | PROT_CPU_WRITE | PROT_CPU_EXEC)) != 0) {
		EXIT("unsupported program-memory protection: 0x%08x\n", protection);
	}
	return protection;
}

static std::vector<VirtualRanges::Range> RequireGuestRuntimeMemory(uint64_t vaddr, uint64_t size) {
	std::vector<VirtualRanges::Range> ranges;
	if (g_virtual_ranges == nullptr || !g_virtual_ranges->QuerySpan(vaddr, size, &ranges) ||
	    std::any_of(ranges.begin(), ranges.end(), [](const auto& range) {
		    return range.type != VirtualRangeType::Code && range.type != VirtualRangeType::Runtime;
	    })) {
		EXIT("guest runtime range is not fully mapped: addr=0x%016" PRIx64 " size=0x%016" PRIx64
		     "\n",
		     vaddr, size);
	}
	return ranges;
}

static uint64_t CommitGuestRuntimeMemory(uint64_t vaddr, uint64_t mapped_size, VirtualMemory::Mode mode, const char* name, VirtualRangeType type, const char** error,bool fresh_program=false) {
	// The memory operation lock keeps the chosen interval free until unmap and publication finish.
	// Code ranges keep the unmap: their fresh path (WithFreshProgramRange) also requires no GPU code preparation.
	if(!fresh_program && (type==VirtualRangeType::Code || !SkipFreshGpuUnmap(vaddr,mapped_size))) UnmapGpuRange(vaddr,mapped_size,FreshGpuUnmapOrigin());
	if (!g_guest_address_space->Commit(vaddr, mapped_size, mode)) {
  *error="guest_address_space_commit_failed";
		return 0;
	}
	if (!g_virtual_ranges->Add(vaddr, mapped_size, 0, ProgramProtection(mode), 0, type, name)) {
		if(!g_guest_address_space->ReleaseCommitted(vaddr,mapped_size)) EXIT("guest memory release after publication failure failed\n");
  *error="virtual_range_publication_failed";
		return 0;
	}
	MapGpuRange(vaddr, mapped_size);
 return vaddr;
}

static uint64_t AllocateGuestRuntimeMemory(uint64_t search_addr, uint64_t size,
                                           VirtualMemory::Mode mode, const char* name,
                                           VirtualRangeType type, bool fixed) {
 const auto diagnose=[]([[maybe_unused]] const char* stage) {
#if defined(KYTY_FEX_GUEST)
  if (g_vm_private_page) std::fprintf(stderr,"RUNTIME_ALLOC_REFUSED stage=%s\n",stage);
#endif
 };
	std::unique_lock<OperationMutex> memory_operation_lock(g_memory_operation_mutex,std::defer_lock);
#if defined(KYTY_FEX_GUEST)
	if (g_vm_private_page && Graphics::GuestGpu::IsGpuThread()) {
		if (!memory_operation_lock.try_lock()) { diagnose("gpu_vm_lock_busy"); return 0; }
	} else
#endif
	memory_operation_lock.lock();
#if defined(KYTY_FEX_GUEST)
	if (g_vm_pending && (!g_vm_runtime || type!=VirtualRangeType::Runtime || mode!=VirtualMemory::Mode::ReadWrite || fixed)) { diagnose("pending_vm_allocation_shape"); return 0; }
#endif
#if defined(KYTY_FEX_GUEST)
	if (g_vm_private_page && g_gpu_resources && !Graphics::GuestGpu::IsGpuThread()) {
		if (!g_vm_pending || !g_vm_added.empty() || size!=0x4000) { diagnose("private_route_transaction_shape"); return 0; }
		std::unique_lock gpu_domain(g_program_gpu_domain,std::try_to_lock);
		if (!gpu_domain.owns_lock()) { diagnose("private_runtime_gpu_domain_busy"); return 0; }
		const auto generation=g_vm_generation;
		auto* const renderer=g_gpu_resources;
		memory_operation_lock.unlock();
		static constexpr char vm_busy[]="cp_vm_lock_busy";
		bool vm_lock_busy=false;
		const auto allocate=[&]() -> uint64_t {
			std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
			if (!operation.owns_lock()) {
				vm_lock_busy=true;
				std::fputs("RUNTIME_ALLOC_REFUSED stage=cp_vm_lock_busy\n",stderr);
				return 0;
			}
			if (!g_vm_pending || g_vm_generation!=generation || !g_vm_added.empty()) {
				const char* stage=!g_vm_pending ? "cp_vm_transaction_absent" : g_vm_generation!=generation ? "cp_vm_generation_changed" : "cp_vm_mapping_already_added";
				std::fprintf(stderr,"RUNTIME_ALLOC_REFUSED stage=%s\n",stage);
				return 0;
			}
			struct RestoreFlags { bool runtime=g_vm_runtime,private_page=g_vm_private_page; ~RestoreFlags() { g_vm_runtime=runtime; g_vm_private_page=private_page; } } restore;
			g_vm_runtime=true; g_vm_private_page=true;
			return AllocateGuestRuntimeMemory(search_addr,size,mode,name,type,fixed);
		};
		uint64_t guest=0;
		const char* retry=RetryVmContention(vm_busy,[&]() -> const char* {
			vm_lock_busy=false;
			guest=renderer->PrivateRuntimeAllocationGuest(allocate);
			EXIT_IF(vm_lock_busy && guest!=0);
			return vm_lock_busy ? vm_busy : nullptr;
		});
		if(retry) diagnose("cp_vm_lock_retry_exhausted");
		return guest;
	}
#endif

	constexpr uint64_t GuestPageSize = 0x4000;
	if (size == 0 || size > UINT64_MAX - (GuestPageSize - 1u) || name == nullptr ||
	    (fixed && (search_addr == 0 || (search_addr & (GuestPageSize - 1u)) != 0))) {
		diagnose("allocation_arguments_invalid");
		return 0;
	}
	const auto mapped_size = (size + GuestPageSize - 1u) & ~(GuestPageSize - 1u);
	const auto vaddr =
	    fixed ? search_addr : FindGuestFreeRange(search_addr, mapped_size, GuestPageSize);
	if (vaddr == 0 || g_virtual_ranges->HasOverlap(vaddr, mapped_size)) {
		diagnose("guest_free_range_unavailable");
		return 0;
	}
#if defined(KYTY_FEX_GUEST)
	if (g_vm_private_page && g_gpu_resources && !g_gpu_resources->PreparePrivateRuntime(vaddr,mapped_size)) { diagnose("private_runtime_preparation_failed"); return 0; }
	try {
#endif
	const char* commit_error=nullptr;
 if (!CommitGuestRuntimeMemory(vaddr,mapped_size,mode,name,type,&commit_error)) { diagnose(commit_error); return 0; }
#if defined(KYTY_FEX_GUEST)
	if (g_vm_pending) g_vm_added.emplace_back(vaddr,mapped_size);
#endif
	return vaddr;
#if defined(KYTY_FEX_GUEST)
	} catch (...) {
		if (g_vm_private_page) {
			std::fputs("RUNTIME_ALLOCATION_EXCEPTION ownership=unproven resume=0\n",stderr);
			std::fflush(stderr);
			std::_Exit(10);
		}
		throw;
	}
#endif
}

#if defined(KYTY_FEX_GUEST)
const char* RetryVmContention(const char* vm_busy,const std::function<const char*()>& attempt,std::chrono::steady_clock::time_point deadline) {
 using Clock=std::chrono::steady_clock;
 deadline=std::min(deadline,Clock::now()+GuestStallLimit);
 for(bool retry=false;Clock::now()<deadline;retry=true) {
  if(retry) {
   // Leave the CP free to service the current owner. Drop the probe before restarting the operation.
   std::this_thread::sleep_until(std::min(deadline,Clock::now()+std::chrono::milliseconds(2)));
   if(Clock::now()>=deadline) break;
   std::unique_lock available(g_memory_operation_mutex,std::try_to_lock);
   if(!available.owns_lock()) continue;
   available.unlock();
   NotifyPm4MemoryUnlock(true);
  }
  if(Clock::now()>=deadline) return vm_busy;
  const char* error=attempt();
  if(error!=vm_busy || Graphics::GuestGpu::IsGpuThread()) return error;
 }
 return vm_busy;
}
#endif

ProgramMemoryPlan::ProgramMemoryPlan(uint64_t search, uint64_t size, const char* name, bool runtime):m_gpu_lock(g_program_gpu_domain,std::try_to_lock),m_lock(g_memory_operation_mutex,std::try_to_lock),m_size(size),m_runtime(runtime),m_name(name) {
 // Never wait here: the runtime caller holds E exclusive. FROZEN_MEMORY_BUSY_* are transient; the caller drops E and retries.
 if(!m_gpu_lock.owns_lock()) { m_error="FROZEN_MEMORY_BUSY_GPU_DOMAIN"; return; }
 if(!m_lock.owns_lock()) { m_error="FROZEN_MEMORY_BUSY_MEMORY"; return; }
 if(!g_guest_address_space || !g_virtual_ranges || !Common::GuestMemory::FexDomain() || (!m_runtime && g_gpu_resources)) { m_error="FROZEN_MEMORY_DOMAIN"; return; }
#if defined(KYTY_FEX_GUEST)
 // The pending creation belongs to another thread (global, released at its EndCreateVm); the two flags are this thread's own.
 if(g_vm_pending) { m_error="FROZEN_MEMORY_BUSY_VM_PENDING"; return; }
 if(g_vm_runtime || g_vm_private_page) { m_error="FROZEN_MEMORY_TRANSACTION"; return; }
#endif
 if(!size || (size&0x3fff) || size>UINT64_MAX-0x3fff) { m_error="FROZEN_MEMORY_SIZE"; return; }
 m_address=FindGuestFreeRange(search,size,0x4000);
 if(!m_address || m_address>UINT64_MAX-size || !Common::GuestMemory::Valid(m_address,size) || g_virtual_ranges->HasOverlap(m_address,size)) m_error="FROZEN_MEMORY_UNAVAILABLE";
}

uint64_t ProgramMemoryPlan::Commit() {
 if(m_error || !m_lock.owns_lock() || !m_address) EXIT("FROZEN_MEMORY_PLAN_DIVERGED\n");
 const char* error=nullptr;
 uint64_t address=0;
 const auto commit=[&] {
  address=CommitGuestRuntimeMemory(m_address,m_size,VirtualMemory::Mode::ExecuteReadWrite,m_name.c_str(),VirtualRangeType::Code,&error,m_runtime);
 };
 const auto runtime_commit=[&]() -> const char* {
  if(g_direct_cpu_transaction) return "BOOT_MODULE_VM_MUTATION";
  DirectCpuMutation reservation(true);
  if(!reservation.Begin(m_address,m_size,0,0,false)) return "BOOT_MODULE_VM_LEASE";
  if(g_gpu_resources) {
   if(!g_gpu_resources->WithFreshProgramRange(m_address,m_size,commit)) return "BOOT_MODULE_GPU_RANGE";
  } else commit();
  return nullptr;
 };
 if(m_runtime) {
  const char* refused=nullptr;
  if(g_gpu_resources) {
   // GPU retirement can access VM and the runtime linker. Keep only the renderer lifetime pin while waiting.
   m_lock.unlock();
   static constexpr char vm_busy[]="BOOT_MODULE_VM_BUSY";
   const auto attempt=[&] {
    return g_gpu_resources->SetFlipMemoryEffectGuest([&]() -> const char* {
     try {
      std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
      if(!operation.owns_lock()) return vm_busy;
      if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->ContainsFree(m_address,m_size) ||
         g_virtual_ranges->HasOverlap(m_address,m_size)) return "BOOT_MODULE_VM_RANGE_CHANGED";
#if defined(KYTY_FEX_GUEST)
      if(g_vm_pending) return vm_busy;
      if(g_vm_runtime || g_vm_private_page) return "BOOT_MODULE_VM_MUTATION";
#endif
      return runtime_commit();
     } catch(...) { return "BOOT_MODULE_GPU_COMMIT_EXCEPTION"; }
    },CommandOriginGuest::PrivateMemoryEffect,true);
   };
   refused=attempt();
   // Busy before any VM effect: never wait under the caller's E; it drops E and retries the whole admission.
   if(refused==vm_busy) { m_error="FROZEN_MEMORY_BUSY_COMMIT"; return 0; }
   // Withdrawn unstarted: an in-place CP loop (draw publish, LOD stats) waits for this caller's E and serves no such effect.
   if(refused && std::string_view(refused)=="AGC_SET_FLIP_CP_EPOCH_YIELD") { m_error="FROZEN_MEMORY_BUSY_CP_EPOCH"; return 0; }
   if(!refused) std::fprintf(stderr,"BOOT_MODULE_RENDERER_RANGE guest=%llx bytes=%llu result=%s authority=gpu\n",
                            (unsigned long long)m_address,(unsigned long long)m_size,address==m_address ? "mapped" : "failed");
  } else refused=runtime_commit();
  if(refused) {
   std::fprintf(stderr,"STOP BOOT_MODULE_GPU_AUTHORITY reason=%s published_handle=0\n",refused);
   std::fflush(stderr);
   std::_Exit(10);
  }
 } else commit();
 if(address!=m_address && m_runtime) {
  std::fprintf(stderr,"STOP BOOT_MODULE_VM_COMMIT reason=%s published_handle=0\n",error ? error : "address");
  std::_Exit(10);
 }
 if(address!=m_address) EXIT("FROZEN_MEMORY_COMMIT_DIVERGED stage=%s\n",error ? error : "address");
 if(m_lock.owns_lock()) m_lock.unlock(); // AddGuestCode subsequently takes R.
 if(m_runtime) m_gpu_lock.unlock();
 m_address=0;
 return address;
}

uint64_t AllocateProgramMemory(uint64_t search_addr, uint64_t size, VirtualMemory::Mode mode,
                               const char* name) {
	return AllocateGuestRuntimeMemory(search_addr, size, mode, name, VirtualRangeType::Code, false);
}

void ChargeFlexibleMemory(uint64_t size) {
	g_flexible_memory->Charge(size);
}

void ReleaseFlexibleMemory(uint64_t size) {
	g_flexible_memory->Release(size);
}

void SetProgramMemoryProtection(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	DirectCpuMutation mutation;
	EXIT_IF(DirectPm4ProtectionBusy(vaddr,size,ProgramProtection(mode)) || !mutation.Begin(vaddr,size,0,0,false));

	const auto ranges = RequireGuestRuntimeMemory(vaddr, size);
	if (std::any_of(ranges.begin(), ranges.end(),
	                [](const auto& range) { return range.type != VirtualRangeType::Code; })) {
		EXIT("program-memory range is not fully mapped: addr=0x%016" PRIx64 " size=0x%016" PRIx64
		     "\n",
		     vaddr, size);
	}

	const auto host_mode = VirtualMemory::IsExecute(mode) ? VirtualMemory::Mode::ExecuteReadWrite
	                                                      : VirtualMemory::Mode::ReadWrite;
	EXIT_IF(!g_guest_address_space->Protect(vaddr, size, host_mode));
	g_virtual_ranges->Protect(vaddr, size, ProgramProtection(mode));
}

uint64_t AllocateRuntimeMemory(uint64_t search_addr, uint64_t size, VirtualMemory::Mode mode,
                               const char* name, bool fixed) {
	return AllocateGuestRuntimeMemory(search_addr, size, mode, name, VirtualRangeType::Runtime,
	                                  fixed);
}

// The projection is CPU-only and immutable once published. In particular it must never
// enter the renderer's mapped ranges, so allocating or releasing it cannot wait for the CP.
uint64_t PublishJsonProjection(std::span<const std::byte> bytes) {
	std::lock_guard operation(g_memory_operation_mutex);
	constexpr uint64_t page = 0x4000;
	if (bytes.empty() || bytes.size() > UINT64_MAX - (page - 1)) return 0;
#if defined(KYTY_FEX_GUEST)
	if (g_vm_pending) return 0;
#endif
	const auto size = (bytes.size() + page - 1) & ~(page - 1);
	const auto address = FindGuestFreeRange(0, size, page);
	if (!address || !Common::GuestMemory::Valid(address, size) ||
	    !g_guest_address_space->Commit(address, size, VirtualMemory::Mode::ReadWrite)) return 0;
	const auto rollback = [&] { EXIT_IF(!g_guest_address_space->ReleaseCommitted(address, size)); };
	std::memcpy(Common::GuestMemory::Pointer<char>(address, size), bytes.data(), bytes.size());
	if (!g_guest_address_space->Protect(address, size, VirtualMemory::Mode::Read)) {
		rollback();
		return 0;
	}
	try {
		if (g_virtual_ranges->Add(address, size, 0, PROT_CPU_READ, 0, VirtualRangeType::JsonProjection, "fex_json_projection", true)) return address;
	} catch (const std::bad_alloc&) {
		rollback();
		throw;
	}
	rollback();
	return 0;
}

bool ReleaseJsonProjection(uint64_t address) {
	std::lock_guard operation(g_memory_operation_mutex);
	VirtualRanges::Range range{};
	if (!g_virtual_ranges->Query(address, 0, &range) || range.start != address ||
	    range.type != VirtualRangeType::JsonProjection || range.protection != PROT_CPU_READ) return false;
	DirectCpuMutation mutation;
	if (DirectPm4UnmapBusy(address,range.size) || !mutation.Begin(address,range.size)) return false;
	return g_guest_address_space->ReleaseCommitted(address, range.size) &&
	       g_virtual_ranges->Remove(address, range.size);
}

// CPU-only immutable guest code stub: never enters the renderer's mapped ranges or GPU page tracking.
uint64_t PublishImmutableCodeStub(uint64_t search_addr, std::span<const uint8_t> code, const char* name,
                                  std::chrono::steady_clock::time_point deadline,
                                  bool (*overlaps_code)(uint64_t, uint64_t), uint64_t* vm_before,
                                  bool* mutated, const char** error) {
	if (error != nullptr) *error = nullptr;
	if (mutated != nullptr) *mutated = false;
	if (vm_before != nullptr) *vm_before = 0;
	constexpr uint64_t page_size = 0x4000;
	if (code.empty() || code.size() > page_size || name == nullptr || *name == '\0' || !Common::GuestMemory::FexDomain()) {
		if (error != nullptr) *error = "BOOT_DLSYM_STUB_INSTALL";
		return 0;
	}
#if defined(KYTY_FEX_GUEST)
	FiberMemoryGuard memory(deadline);
	if (!memory.owns_lock()) {
		if (error != nullptr) *error = "BOOT_DLSYM_MEMORY_TIMEOUT";
		return 0;
	}
#else
	std::unique_lock<OperationMutex> memory(g_memory_operation_mutex, std::defer_lock);
	if (deadline == std::chrono::steady_clock::time_point::max()) {
		memory.lock();
	} else {
		while (!memory.try_lock()) {
			if (std::chrono::steady_clock::now() >= deadline) {
				if (error != nullptr) *error = "BOOT_DLSYM_MEMORY_TIMEOUT";
				return 0;
			}
			std::this_thread::yield();
		}
		if (std::chrono::steady_clock::now() >= deadline) {
			if (error != nullptr) *error = "BOOT_DLSYM_MEMORY_TIMEOUT";
			return 0;
		}
	}
#endif
	if (std::chrono::steady_clock::now() >= deadline) {
		if (error != nullptr) *error = "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
		return 0;
	}
	if (g_guest_address_space == nullptr || g_virtual_ranges == nullptr) {
		if (error != nullptr) *error = "FROZEN_MEMORY_DOMAIN";
		return 0;
	}
#if defined(KYTY_FEX_GUEST)
	if (g_vm_pending || g_vm_runtime || g_vm_private_page) {
		if (error != nullptr) *error = "FROZEN_MEMORY_TRANSACTION";
		return 0;
	}
#endif
	const uint64_t begin = search_addr != 0 ? search_addr : GUEST_DEFAULT_MAP_BASE;
	const uint64_t end   = HOST_USER_MAX + 1u;
	uint64_t address     = 0;
	for (uint64_t current = begin; current < end && page_size <= end - current;) {
		uint64_t candidate = 0;
		if (!g_guest_address_space->TryFindFreeAlignedUntil(current, end, page_size, page_size, deadline, &candidate)) {
			if (error != nullptr) *error = "BOOT_DLSYM_SPACE_TIMEOUT";
			return 0;
		}
		if (candidate == 0) {
			break;
		}
		VirtualRanges::Range overlap {};
		bool overlapped = false;
		if (!g_virtual_ranges->TryQueryOverlapUntil(candidate, page_size, &overlap, deadline, &overlapped)) {
			if (error != nullptr) *error = "BOOT_DLSYM_MEMORY_TIMEOUT";
			return 0;
		}
		if (!overlapped) {
			address = candidate;
			break;
		}
		if (overlap.size > UINT64_MAX - overlap.start) {
			break;
		}
		current = overlap.start + overlap.size;
	}
	if (address == 0 || (address & (page_size - 1u)) != 0 || address > UINT64_MAX - page_size ||
	    !Common::GuestMemory::Valid(address, page_size)) {
		if (error != nullptr) *error = "FROZEN_MEMORY_UNAVAILABLE";
		return 0;
	}
	if (overlaps_code != nullptr && overlaps_code(address, page_size)) {
		if (error != nullptr) *error = "BOOT_MODULE_EXEC_HISTORY_ACTIVE_CHILD";
		return 0;
	}
	if (std::chrono::steady_clock::now() >= deadline) {
		if (error != nullptr) *error = "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
		return 0;
	}
#if defined(KYTY_FEX_GUEST)
	if (vm_before != nullptr) *vm_before = g_vm_generation;
#endif
	using Status = GuestAddressSpace::ImmutableCommitStatus;
	bool local_mutated = false;
	switch (g_guest_address_space->CommitImmutableReadOnlyUntil(address, page_size, code, 0xcc, deadline,
	                                                          mutated != nullptr ? *mutated : local_mutated)) {
		case Status::Committed:
			break;
		case Status::Timeout:
			if (error != nullptr) *error = "BOOT_DLSYM_SPACE_TIMEOUT";
			return 0;
		case Status::Unavailable:
			if (error != nullptr) *error = "FROZEN_MEMORY_UNAVAILABLE";
			return 0;
		case Status::CommitFailed:
			if (error != nullptr) *error = "BOOT_DLSYM_STUB_INSTALL";
			return 0;
		case Status::ProtectFailed:
			std::fputs("STOP BOOT_DLSYM_STUB_PROTECT published_handle=0 resume=0\n", stderr);
			std::fflush(stderr);
			std::_Exit(77);
	}
	const auto range_deadline = std::chrono::steady_clock::now() + GuestStallLimit;
	try {
		if (!g_virtual_ranges->TryAddUntil(address, page_size, 0, PROT_CPU_READ | PROT_CPU_EXEC, 0,
		                                   VirtualRangeType::Code, name, true, true, range_deadline)) {
			std::fputs("STOP BOOT_DLSYM_STUB_RANGE published_handle=0 resume=0\n", stderr);
			std::fflush(stderr);
			std::_Exit(77);
		}
	} catch (...) {
		std::fputs("STOP BOOT_DLSYM_STUB_RANGE published_handle=0 resume=0\n", stderr);
		std::fflush(stderr);
		std::_Exit(77);
	}
	Common::VirtualMemory::FlushInstructionCache(Common::GuestMemory::HostAddress(address, page_size), page_size);
	return address;
}

uint64_t AllocateGuestStackMemory(uint64_t search_addr, uint64_t size, VirtualMemory::Mode mode,
                                  const char* name) {
	const auto vaddr =
	    AllocateGuestRuntimeMemory(search_addr, size, mode, name, VirtualRangeType::Stack, false);
	if (vaddr != 0 && g_alloc_callback != nullptr) {
		g_alloc_callback(vaddr, size);
	}
	return vaddr;
}

bool ProtectGuestMemory(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode,
                        VirtualMemory::Mode* old_mode) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	constexpr uint64_t                    GuestPageSize = 0x4000;
	if (vaddr == 0 || size == 0 || size > UINT64_MAX - (vaddr & (GuestPageSize - 1u))) {
		return false;
	}
	const auto aligned_addr = vaddr & ~(GuestPageSize - 1u);
	const auto aligned_size =
	    (size + (vaddr - aligned_addr) + GuestPageSize - 1u) & ~(GuestPageSize - 1u);
	const auto ranges = RequireGuestRuntimeMemory(aligned_addr, aligned_size);
	DirectCpuMutation mutation;
	if (DirectPm4ProtectionBusy(aligned_addr,aligned_size,ProgramProtection(mode)) || !mutation.Begin(aligned_addr,aligned_size,0,0,false)) return false;
	if (old_mode != nullptr) {
		*old_mode = static_cast<VirtualMemory::Mode>(
		    ranges.front().protection & (PROT_CPU_READ | PROT_CPU_WRITE | PROT_CPU_EXEC));
	}
	if (!g_guest_address_space->Protect(aligned_addr, aligned_size, mode)) {
		return false;
	}
	g_virtual_ranges->Protect(aligned_addr, aligned_size, ProgramProtection(mode));
	return true;
}

bool ProtectGuestHostMemory(uint64_t vaddr, uint64_t size, VirtualMemory::Mode mode, const char* source) {
	if (g_guest_address_space == nullptr) return false;
	// Identity view: the JIT stores straight to these pages, so a tracker mode never grants more than the host rights of each
	// range's own protection (DecodeMemoryProtection: GPU-only ranges keep the rights the CP and the renderer use). Capped range
	// by range; holes keep the tracker's mode. Waits at most 100 us for the range table: a busy table keeps the tracker's mode.
	std::vector<VirtualRanges::Range> ranges;
	if (Common::GuestMemory::guest_identity && g_virtual_ranges != nullptr && (static_cast<uint32_t>(mode) & 3u) != 0 && size <= UINT64_MAX - vaddr && g_virtual_ranges->TryQueryFragmentsUntil(vaddr, size, &ranges, std::chrono::steady_clock::now() + std::chrono::microseconds(100))) {
		const auto capped = [mode](int protection) {
			VirtualMemory::Mode base = VirtualMemory::Mode::NoAccess;
			const uint32_t      cap  = DecodeMemoryProtection(protection, &base) ? (static_cast<uint32_t>(base) & 3u) : 0u;
			return static_cast<VirtualMemory::Mode>((static_cast<uint32_t>(mode) & ~3u) | (static_cast<uint32_t>(mode) & cap));
		};
		// Contiguous pieces of the same mode form one segment, protected once.
		uint64_t            seg      = vaddr;
		uint64_t            at       = vaddr;
		VirtualMemory::Mode seg_mode = mode;
		const auto piece = [&](uint64_t stop, VirtualMemory::Mode piece_mode) {
			if (stop == at) return true;
			if (piece_mode != seg_mode && at != seg) {
				if (!g_guest_address_space->ProtectTransient(seg, at - seg, seg_mode, source)) return false;
				seg = at;
			}
			seg_mode = piece_mode;
			at       = stop;
			return true;
		};
		for (const auto& range: ranges) {
			if (!piece(range.start, mode) || !piece(range.start + range.size, capped(range.protection))) return false;
		}
		return piece(vaddr + size, mode) && g_guest_address_space->ProtectTransient(seg, at - seg, seg_mode, source);
	}
	return g_guest_address_space->ProtectTransient(vaddr, size, mode, source);
}

bool FreeGuestMemory(uint64_t vaddr, uint64_t size) {
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	constexpr uint64_t GuestPageSize = 0x4000;
	if (vaddr == 0 || size == 0 || size > UINT64_MAX - (GuestPageSize - 1u)) {
		return false;
	}
	const auto mapped_size = (size + GuestPageSize - 1u) & ~(GuestPageSize - 1u);
	const auto ranges=RequireGuestRuntimeMemory(vaddr,mapped_size);
	DirectCpuMutation mutation;
	if (DirectPm4UnmapBusy(vaddr,mapped_size) || !mutation.Begin(vaddr,mapped_size)) return false;
	UnmapGpuRange(vaddr,mapped_size,ReleaseGpuUnmapOrigin(ranges));
	return g_guest_address_space->ReleaseCommitted(vaddr, mapped_size) &&
	       g_virtual_ranges->Remove(vaddr, mapped_size);
}

// The ABI entry points and batch operations hold g_memory_operation_mutex.
static int ProtectMemory(const void* addr, size_t len, int prot) {
	auto vaddr = reinterpret_cast<uint64_t>(addr);

	LOGF("\t addr = 0x%016" PRIx64 "\n"
	     "\t len  = 0x%016" PRIx64 "\n"
	     "\t prot = 0x%08" PRIx32 "\n",
	     vaddr, static_cast<uint64_t>(len), static_cast<uint32_t>(prot));

	constexpr uint64_t PAGE_SIZE    = 0x4000;
	auto               aligned_addr = vaddr & ~(PAGE_SIZE - 1);
	const auto         page_offset  = vaddr - aligned_addr;
	if (len > UINT64_MAX - (PAGE_SIZE - 1) - page_offset) {
		return KERNEL_ERROR_EINVAL;
	}
	auto aligned_len = (len + page_offset + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

	if (aligned_len == 0) {
		return OK;
	}

	VirtualMemory::Mode mode     = VirtualMemory::Mode::NoAccess;

	if (!DecodeMemoryProtection(prot, &mode) ||
	    !g_guest_address_space->Owns(aligned_addr, aligned_len)) {
		return KERNEL_ERROR_EINVAL;
	}
	// Reserved ranges and holes have nothing to protect.
	std::vector<VirtualRanges::Range> ranges;
	g_virtual_ranges->QueryFragments(aligned_addr, aligned_len, &ranges);
	if (std::ranges::any_of(ranges, [](const auto& range) { return range.type == VirtualRangeType::JsonProjection || range.gpu_excluded; })) return KERNEL_ERROR_EACCES;
	DirectCpuMutation mutation;
	if (DirectPm4ProtectionBusy(aligned_addr,aligned_len,prot) || !mutation.Begin(aligned_addr,aligned_len,0,0,false,false,HostReadRemoved(prot))) return KERNEL_ERROR_EBUSY;
	for (const auto& range: ranges) {
		if (!IsCommittedRangeType(range.type)) continue;
#if defined(KYTY_FEX_GUEST)
		if (range.type == VirtualRangeType::Direct) g_physical_memory->DropGuard(range.start, range.size);
#endif
		if (!g_guest_address_space->Protect(range.start, range.size, mode)) {
			EXIT("host memory-protection update failed: addr=0x%016" PRIx64 " size=0x%016" PRIx64
			     " prot=0x%08x\n",
			     range.start, range.size, prot);
		}
		RestoreGpuWatches(range.start, range.size, mode);
		g_virtual_ranges->Protect(range.start, range.size, prot);
	}
	return OK;
}

#include "fiberInitialize.inc.h"
#include "kernelCreateSema.inc.h"
#undef mach_vm_write

#if defined(KYTY_FEX_GUEST)
// Internal helper only; caller owns GPUdomain then Memory through validation and any copy.
static LoaderMemoryQuery LoaderMemory8Locked(uint64_t address,bool observation) {
 LoaderMemoryQuery result; result.address=address; result.size=8;
 if(!address || address%8 || !Common::GuestMemory::Valid(address,8)) return result;
 std::vector<VirtualRanges::Range> ranges;
 if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(address,8) || !g_virtual_ranges->QuerySpan(address,8,&ranges,1)) { result.status=LoaderMemoryStatus::Unowned; return result; }
 const auto& range=ranges.front(); result.mapping=range.type==VirtualRangeType::Code ? LoaderMemoryMapping::Code : LoaderMemoryMapping::Other; result.protection=range.protection;
 if(range.type!=VirtualRangeType::Code) { result.status=LoaderMemoryStatus::UnsupportedMapping; return result; }
 if(range.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) { result.status=LoaderMemoryStatus::ProtectionRefused; return result; }
 // Private is the anonymous arena mapping, not the shared backing store used by Direct aliases.
 if(!g_guest_address_space->InventoryPrivate(address,8)) { result.status=LoaderMemoryStatus::PrivateBackingUnproven; return result; }
 result.private_backing=true;
 // Memory has no pure proof that renderer references/callbacks are closed in this domain.
 if(!observation && g_gpu_resources) { result.status=LoaderMemoryStatus::GpuDomainUnproven; return result; }
 if(!g_guest_address_space->HostReadProof(address,8,true,true) || !FiberHostRights(address,8,observation ? VM_PROT_READ : (VM_PROT_READ|VM_PROT_WRITE))) { result.status=LoaderMemoryStatus::HostProtectionUnproven; return result; }
 mach_vm_address_t host=Common::GuestMemory::HostAddress(address,8),start=host; mach_vm_size_t bytes=0;
 vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
 const auto rc=mach_vm_region(mach_task_self(),&start,&bytes,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
 if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
 if(rc!=KERN_SUCCESS || start>host || bytes>UINT64_MAX-start || bytes<8 || host-start>bytes-8 || info.shared) { result.status=LoaderMemoryStatus::HostAliasUnproven; return result; }
 result.status=LoaderMemoryStatus::PrivateCpuReadWrite;
 return result;
}
LoaderMemoryQuery QueryLoaderMemory8(uint64_t address) noexcept {
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 LoaderMemoryQuery result; result.address=address; result.size=8;
 if(!address || address%8 || !Common::GuestMemory::Valid(address,8)) return result;
 try {
  std::unique_lock gpu_domain(g_program_gpu_domain,std::try_to_lock);
  if(!gpu_domain.owns_lock()) { result.status=LoaderMemoryStatus::GpuDomainUnproven; return result; }
  FiberMemoryGuard memory;
  return LoaderMemory8Locked(address,false);
 } catch(...) { result.status=LoaderMemoryStatus::QueryFailed; return result; }
}
#if defined(KYTY_FEX_GUEST)
const char* StageLoaderPrivate(const Loader::FexGuest::LoaderAuthority& authority,uint64_t search,uint64_t size,const char* name,std::span<const LoaderStagingSpan> spans,std::chrono::steady_clock::time_point deadline,LoaderPrivateStaging& result) noexcept {
 if(!Loader::FexGuest::LoaderReadHeldGuest(authority) || result.effect_started || !size || (size&0x3fff) || !name || spans.empty()) return "STAGING_ARGUMENTS";
 result.size=size;
 try {
  std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
  if(!domain.owns_lock()) return "STAGING_GPU_DOMAIN_BUSY";
  auto* renderer=g_gpu_resources;
  const char* error="STAGING_CP_REFUSED";
  const auto stage=[&]() noexcept -> uint64_t {
   try {
    std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
    if(!operation.owns_lock()) { error="STAGING_MEMORY_BUSY"; return 0; }
    result.stage="PREFLIGHT";
    if(std::chrono::steady_clock::now()>=deadline) { error="STAGING_DEADLINE"; return 0; }
    if(!g_guest_address_space || !g_virtual_ranges || !Common::GuestMemory::FexDomain() || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty()) { error="STAGING_VM_DOMAIN"; return 0; }
    result.generation_before=g_vm_generation;
    if(result.generation_before==UINT64_MAX) { error="STAGING_VM_GENERATION"; return 0; }
    const auto base=FindGuestFreeRange(search,size,0x4000);
    if(!base || (base&0x3fff) || !Common::GuestMemory::Valid(base,size) || g_virtual_ranges->HasOverlap(base,size)) { error="STAGING_FREE_RANGE"; return 0; }
    uint64_t bytes_total=0;
    for(const auto& span:spans) if(!span.bytes || !span.size || span.offset>size || span.size>size-span.offset || span.size>UINT64_MAX-bytes_total) { error="STAGING_SOURCE_BOUNDS"; return 0; } else bytes_total+=span.size;
    if(renderer && !renderer->PreparePrivateRuntime(base,size)) { error="STAGING_RENDERER_PREPARATION"; return 0; }
    if(std::chrono::steady_clock::now()>=deadline) { error="STAGING_DEADLINE"; return 0; }
    result.base=base; result.stage="COMMIT"; result.effect_started=true;
    const char* commit_error=nullptr;
    if(CommitGuestRuntimeMemory(base,size,VirtualMemory::Mode::ReadWrite,name,VirtualRangeType::Code,&commit_error)!=base) { error=commit_error ? commit_error : "STAGING_COMMIT"; return 0; }
    result.retained=true; result.generation=g_vm_generation;
    if(result.generation!=result.generation_before+1) { error="STAGING_VM_DELTA"; return 0; }
    result.stage="RIGHTS";
    std::vector<VirtualRanges::Range> ranges;
    if(!g_guest_address_space->Owns(base,size) || !g_guest_address_space->InventoryPrivate(base,size) || !g_virtual_ranges->QuerySpan(base,size,&ranges)) { error="STAGING_PRIVATE_PROVENANCE"; return 0; }
    for(const auto& range:ranges) if(range.type!=VirtualRangeType::Code || range.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) { error="STAGING_PROTECTION"; return 0; }
    if(!g_guest_address_space->HostReadProof(base,size,true,true) || !FiberHostRights(base,size,VM_PROT_READ|VM_PROT_WRITE)) { error="STAGING_HOST_RIGHTS"; return 0; }
    result.stage="COPY";
    auto* destination=Common::GuestMemory::Pointer<uint8_t>(base,size);
    std::memset(destination,0,size);
    for(const auto& span:spans) {
     if(std::chrono::steady_clock::now()>=deadline) { error="STAGING_DEADLINE"; return 0; }
     std::memcpy(destination+span.offset,span.bytes,span.size); result.copied+=span.size;
     if(std::memcmp(destination+span.offset,span.bytes,span.size)) { error="STAGING_COPY_VERIFY"; return 0; }
     result.verified+=span.size; ++result.segments;
    }
    if(std::chrono::steady_clock::now()>=deadline) { error="STAGING_DEADLINE"; return 0; }
    result.stage="PRIVATE_RW_STAGED"; result.complete=true; error=nullptr;
    return base;
   } catch(...) { error=result.effect_started ? "STAGING_POST_EFFECT_EXCEPTION" : "STAGING_PRE_EFFECT_EXCEPTION"; return 0; }
  };
  const auto committed=renderer ? renderer->PrivateRuntimeAllocationGuest(stage) : stage();
  if(!committed && !error) error="STAGING_CP_COMPLETION";
  return error;
 } catch(...) { return result.effect_started ? "STAGING_POST_EFFECT_EXCEPTION" : "STAGING_PRE_EFFECT_EXCEPTION"; }
}

static bool LoaderHostReadWrite(uint64_t address,uint64_t size) {
 if(!Common::GuestMemory::Valid(address,size) || !size) return false;
 const auto start=Common::GuestMemory::HostAddress(address,size);
 if(size>UINT64_MAX-start) return false;
 for(uint64_t cursor=start;cursor<start+size;) {
  mach_vm_address_t at=cursor; mach_vm_size_t extent=0; vm_region_basic_info_data_64_t info{}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
  const auto rc=mach_vm_region(mach_task_self(),&at,&extent,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
  if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
  if(rc!=KERN_SUCCESS || at>cursor || !extent || extent>UINT64_MAX-at || at+extent<=cursor || info.protection!=(VM_PROT_READ|VM_PROT_WRITE)) return false;
  cursor=std::min(start+size,at+extent);
 }
 return true;
}
bool LoaderObjectMirrorPrivate(uint64_t address) noexcept {
 try {
  std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
  return operation.owns_lock() && PrivateRuntimePage(address) && g_guest_address_space->HostReadProof(address,0x4000,true,true) && LoaderHostReadWrite(address,0x4000);
 } catch(...) { return false; }
}
const char* RelocateLoaderPrivate(const Loader::FexGuest::LoaderAuthority& authority,std::span<const LoaderRelocationCell> cells,std::chrono::steady_clock::time_point deadline,LoaderPrivateStaging& staging) noexcept {
 if(!Loader::FexGuest::LoaderReadHeldGuest(authority) || !staging.effect_started || !staging.retained || !staging.complete || staging.relocations_complete || staging.relocation_stores || staging.relocation_verified || !staging.base || staging.size<8 || cells.empty()) return "RELOCATIONS_STAGING_IDENTITY";
 try {
  // Validate authority on its owner thread; the CP callback never reads FEX TLS.
  for(const auto& cell:cells) if(cell.offset%8 || cell.offset>staging.size-8 || cell.offset>UINT64_MAX-staging.base || !Loader::FexGuest::LoaderReadAllows(authority,staging.base+cell.offset,8)) return "RELOCATIONS_AUTHORITY_SPAN";
  std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
  if(!domain.owns_lock()) return "RELOCATIONS_GPU_DOMAIN_BUSY";
  auto* renderer=g_gpu_resources;
  const char* error="RELOCATIONS_CP_REFUSED";
  const auto apply=[&]() noexcept -> uint64_t {
   try {
    std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
    if(!operation.owns_lock()) { error="RELOCATIONS_MEMORY_BUSY"; return 0; }
    if(std::chrono::steady_clock::now()>=deadline) { error="RELOCATIONS_DEADLINE"; return 0; }
    if(!g_guest_address_space || !g_virtual_ranges || !Common::GuestMemory::FexDomain() || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || g_vm_generation!=staging.generation || staging.generation_before==UINT64_MAX || staging.generation!=staging.generation_before+1) { error="RELOCATIONS_VM_GENERATION"; return 0; }
    std::vector<VirtualRanges::Range> ranges;
    if(!Common::GuestMemory::Valid(staging.base,staging.size) || !g_guest_address_space->Owns(staging.base,staging.size) || !g_guest_address_space->InventoryPrivate(staging.base,staging.size) || !g_virtual_ranges->QuerySpan(staging.base,staging.size,&ranges)) { error="RELOCATIONS_PRIVATE_PROVENANCE"; return 0; }
    for(const auto& range:ranges) if(range.type!=VirtualRangeType::Code || range.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) { error="RELOCATIONS_GUEST_RIGHTS"; return 0; }
    if(!g_guest_address_space->HostReadProof(staging.base,staging.size,true,true) || !LoaderHostReadWrite(staging.base,staging.size)) { error="RELOCATIONS_HOST_RIGHTS"; return 0; }
    if(renderer && !renderer->PreparePrivateRuntime(staging.base,staging.size)) { error="RELOCATIONS_RENDERER_PREPARATION"; return 0; }
    staging.stage="PRIVATE_RELOCATIONS";
    for(const auto& cell:cells) {
     if(std::chrono::steady_clock::now()>=deadline) { error="RELOCATIONS_DEADLINE"; return 0; }
     auto* destination=Common::GuestMemory::Pointer<void>(staging.base+cell.offset,8);
     std::memcpy(destination,&cell.value,8); ++staging.relocation_stores;
     const auto observed=*static_cast<const volatile uint64_t*>(destination);
     if(observed!=cell.value) { error="RELOCATIONS_READBACK"; return 0; }
     ++staging.relocation_verified;
    }
    if(std::chrono::steady_clock::now()>=deadline) { error="RELOCATIONS_DEADLINE"; return 0; }
    staging.relocations_complete=staging.relocation_stores==cells.size() && staging.relocation_verified==cells.size();
    if(!staging.relocations_complete) { error="RELOCATIONS_INCOMPLETE"; return 0; }
    staging.stage="PRIVATE_RELOCATIONS_COMPLETE"; error=nullptr;
    return staging.base;
   } catch(...) { error="RELOCATIONS_POST_EFFECT_EXCEPTION"; return 0; }
  };
  const auto completed=renderer ? renderer->PrivateRuntimeAllocationGuest(apply) : apply();
  if(!completed && !error) error="RELOCATIONS_CP_COMPLETION";
  return error;
 } catch(...) { return "RELOCATIONS_POST_EFFECT_EXCEPTION"; }
}

const char* ProtectLoaderProgram(const Loader::FexGuest::LoaderAuthority& authority,uint64_t base,uint64_t size,uint64_t generation,std::span<const LoaderProtectionSpan> spans,std::chrono::steady_clock::time_point deadline) {
 if(!Loader::FexGuest::LoaderReadHeldGuest(authority) || !base || !size || spans.empty() || !Loader::FexGuest::LoaderReadAllows(authority,base,size)) return "LOADER_PROTECT_AUTHORITY";
 bool effect=false;
 try {
  std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
  if(!domain.owns_lock()) return "LOADER_PROTECT_GPU_BUSY";
  const char* error="LOADER_PROTECT_CP";
  const auto apply=[&]() -> uint64_t {
   try {
    std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
    if(!operation.owns_lock()) { error="LOADER_PROTECT_MEMORY_BUSY"; return 0; }
    if(std::chrono::steady_clock::now()>=deadline || !g_guest_address_space || !g_virtual_ranges || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || g_vm_generation!=generation || spans.size()>UINT64_MAX-generation) { error="LOADER_PROTECT_VM"; return 0; }
    std::vector<VirtualRanges::Range> ranges;
    if(!g_guest_address_space->Owns(base,size) || !g_guest_address_space->InventoryPrivate(base,size) || !g_virtual_ranges->QuerySpan(base,size,&ranges) || !g_guest_address_space->HostReadProof(base,size,true,true) || !LoaderHostReadWrite(base,size)) { error="LOADER_PROTECT_BACKING"; return 0; }
    for(const auto& r:ranges) if(r.type!=VirtualRangeType::Code || r.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) { error="LOADER_PROTECT_INITIAL_RIGHTS"; return 0; }
    for(const auto& r:spans) if(!r.size || r.address%0x4000 || r.size%0x4000 || r.address<base || r.address-base>size || r.size>size-(r.address-base) || (int(r.mode)&~(PROT_CPU_READ|PROT_CPU_WRITE|PROT_CPU_EXEC))) { error="LOADER_PROTECT_SPAN"; return 0; }
    const auto before=g_virtual_ranges->SnapshotGuest();
    std::vector<VirtualRanges::Range> expected;
    for(const auto& old:before) {
     std::vector<uint64_t> cuts{old.start,old.start+old.size};
     for(const auto& r:spans) if(old.start<r.address+r.size && r.address<old.start+old.size) { cuts.push_back(std::max(old.start,r.address)); cuts.push_back(std::min(old.start+old.size,r.address+r.size)); }
     std::sort(cuts.begin(),cuts.end()); cuts.erase(std::unique(cuts.begin(),cuts.end()),cuts.end());
     for(size_t i=1;i<cuts.size();++i) {
      auto part=old; part.start=cuts[i-1]; part.size=cuts[i]-cuts[i-1];
      if(old.type==VirtualRangeType::Direct) part.offset+=part.start-old.start;
      for(const auto& r:spans) if(part.start>=r.address && part.start-r.address<r.size) part.protection=ProgramProtection(r.mode);
      expected.push_back(part);
     }
    }
    if(g_gpu_resources && !g_gpu_resources->PreparePrivateRuntime(base,size)) { error="LOADER_PROTECT_RENDERER"; return 0; }
    for(const auto& r:spans) {
     effect=true;
     // Guest execute belongs to FEX; the private host backing remains RW and never executable.
     if(!g_guest_address_space->Protect(r.address,r.size,VirtualMemory::Mode::ReadWrite)) _exit(77);
     g_virtual_ranges->Protect(r.address,r.size,ProgramProtection(r.mode));
    }
    if(g_vm_generation!=generation+spans.size() || std::chrono::steady_clock::now()>=deadline || !LoaderHostReadWrite(base,size)) _exit(77);
    for(const auto& r:expected) {
     ranges.clear();
     if(!g_virtual_ranges->QuerySpan(r.start,r.size,&ranges)) _exit(77);
     for(const auto& v:ranges) if(v.type!=r.type || v.protection!=r.protection || v.memory_type!=r.memory_type || v.disallow_merge!=r.disallow_merge || std::memcmp(v.name,r.name,KERNEL_MAXIMUM_NAME_LENGTH) || v.offset!=(r.type==VirtualRangeType::Direct ? r.offset+v.start-r.start : r.offset)) _exit(77);
    }
    error=nullptr; return base;
   } catch(...) { if(effect) _exit(77); error="LOADER_PROTECT_EXCEPTION"; return 0; }
  };
  const auto completed=g_gpu_resources ? g_gpu_resources->PrivateRuntimeAllocationGuest(apply) : apply();
  if(!completed && !error) error="LOADER_PROTECT_COMPLETION";
  return error;
 } catch(...) { if(effect) _exit(77); return "LOADER_PROTECT_EXCEPTION"; }
}

struct LoaderInitVm {
 uint64_t generation=0,domain=0;
 std::vector<VirtualRanges::Range> ranges;
};
const char* BeginLoaderInitVm(const Loader::FexGuest::LoaderAuthority& authority,std::shared_ptr<const LoaderInitVm>& snapshot,std::chrono::steady_clock::time_point deadline) {
 snapshot.reset();
 static constexpr char vm_busy[]="LOADER_INIT_VM_BUSY";
 return RetryVmContention(vm_busy,[&]() -> const char* {
  if(!Loader::FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_INIT_VM_AUTHORITY";
  FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return vm_busy;
  if(!g_guest_address_space || !g_virtual_ranges || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || g_vm_generation>UINT64_MAX-2) return "LOADER_INIT_VM_STATE";
  auto result=std::make_shared<LoaderInitVm>();
  result->generation=g_vm_generation; result->domain=Common::GuestMemory::base; result->ranges=g_virtual_ranges->SnapshotGuest();
  snapshot=std::move(result); return nullptr;
 },deadline);
}
const char* VerifyLoaderInitVm(const Loader::FexGuest::LoaderAuthority& authority,const std::shared_ptr<const LoaderInitVm>& snapshot,std::vector<uint64_t>& pages,uint64_t& generation,std::chrono::steady_clock::time_point deadline) {
 pages.clear(); generation=0;
 static constexpr char vm_busy[]="LOADER_INIT_VM_BUSY";
 return RetryVmContention(vm_busy,[&]() -> const char* {
  if(!snapshot || !Loader::FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_INIT_VM_AUTHORITY";
  FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return vm_busy;
  if(!g_guest_address_space || !g_virtual_ranges || snapshot->domain!=Common::GuestMemory::base || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || g_vm_generation!=snapshot->generation+2) return "LOADER_INIT_VM_GENERATION";
  const auto current=g_virtual_ranges->SnapshotGuest();
  for(const auto& old:snapshot->ranges) {
   std::vector<VirtualRanges::Range> span;
   if(!g_virtual_ranges->QuerySpan(old.start,old.size,&span)) return "LOADER_INIT_VM_OLD_REMOVED";
   for(const auto& range:span) if(range.type!=old.type || range.protection!=old.protection || range.memory_type!=old.memory_type || range.disallow_merge!=old.disallow_merge || std::memcmp(range.name,old.name,KERNEL_MAXIMUM_NAME_LENGTH)!=0 || range.offset!=(old.type==VirtualRangeType::Direct ? old.offset+range.start-old.start : old.offset)) return "LOADER_INIT_VM_OLD_CHANGED";
  }
  std::vector<uint64_t> added; added.reserve(2);
  for(const auto& range:current) {
   if(!Common::GuestMemory::Valid(range.start,range.size)) return "LOADER_INIT_VM_RANGE";
   uint64_t cursor=range.start,end=range.start+range.size;
   for(const auto& old:snapshot->ranges) {
    if(old.start+old.size<=cursor || old.start>=end) continue;
    if(cursor<old.start) {
     for(;cursor<old.start;cursor+=0x4000) {
      if(cursor%0x4000 || old.start-cursor<0x4000 || added.size()==2) return "LOADER_INIT_VM_NEW_SHAPE";
      added.push_back(cursor);
     }
    }
    cursor=std::max(cursor,std::min(end,old.start+old.size));
   }
   for(;cursor<end;cursor+=0x4000) {
    if(cursor%0x4000 || end-cursor<0x4000 || added.size()==2) return "LOADER_INIT_VM_NEW_SHAPE";
    added.push_back(cursor);
   }
  }
  if(added.size()!=2 || added[0]==added[1]) return "LOADER_INIT_VM_NEW_COUNT";
  for(const auto address:added) {
   std::vector<VirtualRanges::Range> span;
   if(!g_guest_address_space->Owns(address,0x4000) || !g_guest_address_space->InventoryPrivate(address,0x4000) || !g_virtual_ranges->QuerySpan(address,0x4000,&span)) return "LOADER_INIT_VM_NEW_PROVENANCE";
   for(const auto& range:span) if(range.type!=VirtualRangeType::Runtime || range.protection!=(PROT_CPU_READ|PROT_CPU_WRITE) || range.offset || range.memory_type || std::strcmp(range.name,"fex_hle_thunks")!=0) return "LOADER_INIT_VM_NEW_RIGHTS";
   if(!g_guest_address_space->HostReadProof(address,0x4000,true,true) || !LoaderHostReadWrite(address,0x4000)) return "LOADER_INIT_VM_NEW_HOST";
  }
  pages=std::move(added); generation=g_vm_generation; return nullptr;
 },deadline);
}

const char* WriteLoaderMemory8(const Loader::FexGuest::LoaderAuthority& authority,uint64_t address,uint64_t expected,uint64_t value,uint64_t generation,std::chrono::steady_clock::time_point deadline) noexcept {
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 bool effect_started=false;
 try {
  if(!Loader::FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_WRITE_AUTHORITY";
  const auto page_size=uint64_t(getpagesize()),page=address-address%page_size;
  if(!address || address%8 || page_size%Graphics::TRACKER_PAGE_SIZE || !Common::GuestMemory::Valid(page,page_size) || !Loader::FexGuest::LoaderReadAllows(authority,page,page_size)) return "LOADER_WRITE_PAGE_EXCLUSION";
  std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
  if(!domain.owns_lock()) return "LOADER_WRITE_GPU_DOMAIN_BUSY";
  auto* renderer=g_gpu_resources;
  const char* error="LOADER_WRITE_CP_REFUSED";
  const auto apply=[&]() noexcept -> uint64_t {
   try {
    FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) { error="LOADER_WRITE_MEMORY_BUSY"; return 0; }
    if(std::chrono::steady_clock::now()>=deadline) { error="LOADER_WRITE_DEADLINE"; return 0; }
    if(!g_guest_address_space || !g_virtual_ranges || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || g_vm_generation!=generation) { error="LOADER_WRITE_VM_CHANGED"; return 0; }
    std::vector<VirtualRanges::Range> ranges;
    if(!g_guest_address_space->Owns(page,page_size) || !g_guest_address_space->InventoryPrivate(page,page_size) || !g_virtual_ranges->QuerySpan(page,page_size,&ranges)) { error="LOADER_WRITE_PRIVATE_PAGE"; return 0; }
    for(const auto& range:ranges) if(range.type!=VirtualRangeType::Code || range.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) { error="LOADER_WRITE_GUEST_RIGHTS"; return 0; }
    if(LoaderMemory8Locked(address,true).status!=LoaderMemoryStatus::PrivateCpuReadWrite || !g_guest_address_space->HostReadProof(page,page_size,true,true) || !FiberHostRights(page,page_size,VM_PROT_READ)) { error="LOADER_WRITE_HOST_READ"; return 0; }
    auto* destination=Common::GuestMemory::Pointer<void>(address,8);
    uint64_t before=0; std::memcpy(&before,destination,8);
    if(before!=expected) { error="LOADER_WRITE_PREIMAGE"; return 0; }
    std::vector<AgcSetFlipView> views;
    views.reserve(page_size/Graphics::TRACKER_PAGE_SIZE);
    for(uint64_t at=page;at<page+page_size;at+=Graphics::TRACKER_PAGE_SIZE) views.push_back({at,Graphics::TRACKER_PAGE_SIZE,UINT64_MAX});
    const auto store=[&]() -> const char* {
     if(std::chrono::steady_clock::now()>=deadline || g_vm_generation!=generation) return "LOADER_WRITE_COMMIT_CHANGED";
     if(!FiberHostRights(page,page_size,VM_PROT_READ|VM_PROT_WRITE)) return "LOADER_WRITE_HOST_WRITE";
     std::memcpy(&before,destination,8);
     if(before!=expected) return "LOADER_WRITE_PREIMAGE_CHANGED";
     std::memcpy(destination,&value,8);
     if(*static_cast<const volatile uint64_t*>(destination)!=value) return "LOADER_WRITE_READBACK";
     return nullptr;
    };
    // Tracker and texture changes are effects too: never return to guest after an uncertain commit.
    effect_started=true;
    error=renderer ? renderer->WithLoaderCpuWrite(views,store) : store();
    if(error) std::_Exit(77);
    return address;
   } catch(...) {
    if(effect_started) std::_Exit(77);
    error="LOADER_WRITE_PREPARATION_EXCEPTION"; return 0;
   }
  };
  const auto completed=renderer ? renderer->PrivateRuntimeAllocationGuest(apply) : apply();
  if(!completed && effect_started) std::_Exit(77);
  return completed ? nullptr : error;
 } catch(...) {
  if(effect_started) std::_Exit(77);
  return "LOADER_WRITE_PREPARATION_EXCEPTION";
 }
}

const char* ReadLoaderMemory8(const Loader::FexGuest::LoaderAuthority& authority,uint64_t address,uint64_t& value,bool& renderer) noexcept {
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 try {
  if(!Loader::FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_READ_AUTHORITY_REFUSED";
  std::unique_lock gpu_domain(g_program_gpu_domain,std::try_to_lock);
  if(!gpu_domain.owns_lock()) return "LOADER_READ_GPU_DOMAIN_BUSY";
  FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return "LOADER_READ_MEMORY_BUSY";
  renderer=g_gpu_resources!=nullptr;
  const auto page_size=uint64_t(getpagesize()),page=address-address%page_size;
  if(!address || address%8 || !Common::GuestMemory::Valid(address,8) || !Common::GuestMemory::Valid(page,page_size) || !Loader::FexGuest::LoaderReadAllows(authority,address,8)) return "LOADER_READ_RESOURCE_OVERLAP";
  std::vector<VirtualRanges::Range> ranges;
  if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(page,page_size) || !g_virtual_ranges->QuerySpan(page,page_size,&ranges) || !g_guest_address_space->InventoryPrivate(page,page_size)) return "LOADER_READ_PAGE_PROVENANCE";
  for(const auto& r:ranges) if(r.type!=VirtualRangeType::Code || r.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) return "LOADER_READ_PAGE_PROTECTION";
  // New-process root enforcement plus Direct-only GPU writers/WriteBacking refusal exclude dirty/access-watchers on this private incarnation. Upload write-watchers may leave R.
  const auto query=LoaderMemory8Locked(address,true);
  if(query.status!=LoaderMemoryStatus::PrivateCpuReadWrite) return "LOADER_READ_MEMORY_UNPROVEN";
  if(!g_guest_address_space->HostReadProof(page,page_size,true,true) || !FiberHostRights(page,page_size,VM_PROT_READ)) return "LOADER_READ_PAGE_HOST_PROTECTION";
  std::memcpy(&value,reinterpret_cast<const void*>(Common::GuestMemory::HostAddress(address,8)),8);
  return nullptr;
 } catch(...) { return "LOADER_READ_EXCEPTION"; }
}
#endif
#endif

#if defined(KYTY_FEX_GUEST)
const char* AgcSetFlipWrite(uint64_t cursor, uint64_t packet, const std::function<const char*()>& effect) {
	std::lock_guard operation(g_memory_operation_mutex);
	if (!effect || cursor<16 || cursor%8 || packet%4 || !Common::GuestMemory::Valid(cursor-16,56) || !Common::GuestMemory::Valid(packet,24)) return "AGC_SET_FLIP_OUTPUT_BOUNDS";
	if (!CheckGuestWrite(cursor,8) || !CheckGuestWrite(packet,24)) return "AGC_SET_FLIP_OUTPUT_RIGHTS";
	if (DirectPm4ProtectionBusy(cursor,8,PROT_CPU_EXEC) || DirectPm4ProtectionBusy(packet,24,PROT_CPU_EXEC)) return "AGC_SET_FLIP_OUTPUT_BUSY";
	DirectCpuMutation reservation;
	if (!reservation.Begin(cursor-16,56,0,0,false) || !reservation.Begin(packet,24,0,0,false)) return "AGC_SET_FLIP_OUTPUT_BUSY";
	return effect();
}
const char* AgcSetFlipHeader(uint64_t header, const std::function<const char*()>& effect) {
	std::lock_guard operation(g_memory_operation_mutex);
	DirectCpuMutation reservation;
	if (!effect || !reservation.Begin(header,56,0,0,false)) return "AGC_SET_FLIP_OUTPUT_BUSY";
	return effect();
}
const char* AgcSetFlipViews(uint64_t address, uint64_t size, bool write, std::vector<AgcSetFlipView>& views, bool* pm4_busy) {
	std::lock_guard operation(g_memory_operation_mutex);
	if (pm4_busy) *pm4_busy=false;
	if (!size || !Common::GuestMemory::Valid(address,size) || !g_guest_address_space || !g_virtual_ranges || !g_physical_memory) return "AGC_SET_FLIP_OUTPUT_BOUNDS";
	std::vector<VirtualRanges::Range> logical;
	if (!g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&logical)) return "AGC_SET_FLIP_OUTPUT_RIGHTS";
	// Published CP reads follow Read32/Read64 admission; GPU rights alone never authorize a CPU read.
	for (const auto& range:logical) if (!IsCommittedRangeType(range.type) || !(range.protection&(write ? PROT_CPU_WRITE : (PROT_CPU_READ|PROT_CPU_WRITE)))) return "AGC_SET_FLIP_OUTPUT_RIGHTS";
	const uint64_t page=Graphics::TRACKER_PAGE_SIZE,begin=address-address%page,end=address+size,tail=(page-end%page)%page;
	if (tail>UINT64_MAX-end) return "AGC_SET_FLIP_OUTPUT_BOUNDS";
	std::vector<AgcSetFlipView> prepared=views;
	const auto retain=[&](uint64_t at,uint64_t physical) {
		if (at%page || !Common::GuestMemory::Valid(at,page) || !g_guest_address_space->Owns(at,page)) return false;
		std::vector<VirtualRanges::Range> mapped;
		if (!g_virtual_ranges->QuerySpan(at,page,&mapped)) return false;
		for (const auto& range:mapped) if (!IsCommittedRangeType(range.type) || (range.protection&PROT_CPU_EXEC) || (physical!=UINT64_MAX && (range.type!=VirtualRangeType::Direct || range.offset!=physical+range.start-at))) return false;
		if (physical!=UINT64_MAX) {
			if (!g_guest_address_space->BackingMatches(at,page,physical)) return false;
			std::vector<PhysicalMemory::AllocatedBlock> blocks;
			if (!g_physical_memory->GetAllocatedSpan(physical,page,&blocks)) return false;
			for (const auto& block:blocks) if (block.kind!=PhysicalMemory::AllocationKind::Direct) return false;
		}
		if (DirectPm4ProtectionBusy(at,page,PROT_CPU_EXEC)) { if (pm4_busy) *pm4_busy=true; return false; }
		prepared.push_back({at,page,physical});
		return true;
	};
	for (uint64_t at=begin;at<end+tail;at+=page) {
		std::vector<VirtualRanges::Range> mapped;
		if (!g_virtual_ranges->QuerySpan(at,page,&mapped) || mapped.empty()) return "AGC_SET_FLIP_CPU_DESTINATION";
		const bool direct=mapped.front().type==VirtualRangeType::Direct;
		const uint64_t physical=direct ? mapped.front().offset : UINT64_MAX;
		if (!retain(at,physical)) return "AGC_SET_FLIP_CPU_DESTINATION";
		if (direct) {
			bool represented=false;
			for (const auto& alias:g_physical_memory->FindMappings(physical,page)) {
				if (alias.offset!=physical || alias.size!=page || (alias.start!=at && !retain(alias.start,physical))) return "AGC_SET_FLIP_CPU_DESTINATION";
				represented|=alias.start==at;
			}
			if (!represented) return "AGC_SET_FLIP_CPU_DESTINATION";
		} else for (const auto& range:mapped) if (range.type==VirtualRangeType::Direct) return "AGC_SET_FLIP_CPU_DESTINATION";
	}
	const auto by_address=[](const auto& a,const auto& b) { return a.address<b.address || (a.address==b.address && a.physical<b.physical); };
	const auto first_new=prepared.begin()+views.size();
	std::sort(first_new,prepared.end(),by_address);
	// The tracker needs each page, but the mutation can reserve each contiguous union once.
	DirectCpuMutation reservation;
	for (auto first=first_new;first!=prepared.end();) {
		auto next=std::next(first);
		uint64_t stop=first->address+page;
		while (next!=prepared.end() && next->address<=stop) {
			stop=next->address+page;
			++next;
		}
		// Busy, as AgcSetFlipWrite: a live access or a pending mutation of another thread (a GPU watch lease) holds the page.
		if (!reservation.Begin(first->address,stop-first->address,0,0,false)) return "AGC_SET_FLIP_OUTPUT_BUSY";
		first=next;
	}
	if (!views.empty()) std::sort(prepared.begin(),prepared.end(),by_address);
	prepared.erase(std::unique(prepared.begin(),prepared.end()),prepared.end());
	views.swap(prepared);
	return nullptr;
}
bool AddressSpaceExclusiveHeld() noexcept { return t_address_space_exclusive; }
bool TextureCacheLockHeld() noexcept { return g_gpu_resources != nullptr && g_gpu_resources->GetTextureCache().LockHeldBySelf(); }
const char* AgcSetFlipPublication(const std::function<const char*()>& effect) {
	// The effect runs under the GuestAddressSpace mutex, which a shared reader may wait for: never escalate inside it.
	g_memory_operation_mutex.EscalateOwned();
	return g_guest_address_space && effect ? g_guest_address_space->AgcSetFlipPublication(effect) : "INVENTORY_UNPROVEN";
}
bool SetFlipHasRenderer() noexcept { return g_gpu_resources!=nullptr; }
void OperationWitness(uint32_t& holder,uint8_t& escalating) noexcept { g_memory_operation_mutex.WitnessGuest(holder,escalating); }
void NoteCpEpochBusy() noexcept {
	if (g_gpu_resources && Graphics::GuestGpu::IsGpuThread()) g_gpu_resources->GetGpu().NoteInPlaceEpochBusy();
}
const char* SetFlipMemoryEffectGuest(const std::function<const char*()>& effect,CommandOriginGuest origin,const std::function<const char*(const std::function<const char*()>&)>& with_epoch,bool yield_epoch) {
	try {
		const auto operation=[&]() -> const char* {
			if (!effect || g_direct_cpu_transaction) return "AGC_SET_FLIP_CP_ENTRY_REFUSED";
			const auto reserve=[&]() -> const char* {
				DirectCpuMutation reservation(true);
				return effect();
			};
			return with_epoch ? with_epoch(reserve) : reserve();
		};
		return g_gpu_resources ? g_gpu_resources->SetFlipMemoryEffectGuest(operation,origin,yield_epoch) : operation();
	} catch (...) {
		std::fputs("STOP AGC_SET_FLIP_CLOSURE_EXCEPTION resume=0\n",stderr);
		std::fflush(stderr);
		std::_Exit(77);
	}
}
#if defined(KYTY_FEX_GUEST)
const char* MapNamedFlexibleReady(uint64_t len,uint64_t generation) {
 std::lock_guard operation(g_memory_operation_mutex);
 if(!g_guest_address_space || !g_virtual_ranges || !g_flexible_memory || !len || len%0x4000 || len>Common::GuestMemory::Domain || g_alloc_callback || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || generation==UINT64_MAX || g_vm_generation!=generation) return "MAP_NAMED_FLEXIBLE_VM_REFUSED";
 return len<=g_flexible_memory->Available() ? nullptr : "MAP_NAMED_FLEXIBLE_QUOTA";
}
const char* MapNamedFlexibleEffect(const std::function<const char*(bool)>& effect,bool& effect_started) {
 std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
 if(!domain.owns_lock() || !effect) return "MAP_NAMED_FLEXIBLE_GPU_DOMAIN_BUSY";
 const bool renderer=g_gpu_resources!=nullptr;
 // The existing renderer wrapper drains before entering our closure; count that possible effect as well.
 if(renderer) effect_started=true;
 const auto fatal=[](const char* reason) noexcept {
  std::fprintf(stderr,"STOP MAP_NAMED_FLEXIBLE_CP_DISPATCH reason=%s effect_started=1 resume=0\n",reason); std::fflush(stderr); std::_Exit(77);
 };
 try {
  const char* error=SetFlipMemoryEffectGuest([&]() noexcept -> const char* {
   try { return effect(renderer); }
   catch(...) { fatal("CP_EXCEPTION"); }
   return "MAP_NAMED_FLEXIBLE_UNREACHABLE";
  },CommandOriginGuest::SetFlipMapNamedFlexible);
  if(error && effect_started) fatal(error);
  return error;
 } catch(...) {
  if(effect_started) fatal("DISPATCH_EXCEPTION");
  return "MAP_NAMED_FLEXIBLE_DISPATCH_EXCEPTION";
 }
}
const char* MapNamedFlexibleGuest(uint64_t len,int prot,const char* name,uint64_t generation,const std::function<const char*(uint64_t,uint64_t)>& admit,uint64_t& address,bool& effect_started) {
 std::lock_guard operation(g_memory_operation_mutex);
 if(!g_direct_cpu_transaction || !g_guest_address_space || !g_virtual_ranges || !g_flexible_memory || !admit || (prot!=2 && prot!=3) || !name || std::strlen(name)>=32 || !len || len%0x4000 || len>Common::GuestMemory::Domain || g_alloc_callback || g_vm_pending || g_vm_runtime || g_vm_private_page || !g_vm_added.empty() || generation==UINT64_MAX || g_vm_generation!=generation) return "MAP_NAMED_FLEXIBLE_VM_REFUSED";
 const auto available=g_flexible_memory->Available();
 if(len>available) return "MAP_NAMED_FLEXIBLE_QUOTA";
 const auto selected=FindGuestFreeRange(0x200000000,len,0x4000);
 if(!selected || selected%0x4000 || !Common::GuestMemory::Valid(selected,len) || g_virtual_ranges->HasOverlap(selected,len)) return "MAP_NAMED_FLEXIBLE_FREE_RANGE";
 if(const char* error=admit(selected,len)) return error;
 if(g_gpu_resources) {
  auto& buffers=g_gpu_resources->GetBufferCache(); auto& textures=g_gpu_resources->GetTextureCache(); auto& scheduler=g_gpu_resources->GetCommandScheduler();
  if(buffers.IsRegionRegistered(selected,len) || textures.IsRegionRegistered(selected,len) || buffers.HasGpuDirtyBytes(selected,len) || buffers.IsRegionGpuModified(selected,len) || buffers.TryGpuCodeClean(selected,len)!=DirectCpuStatus::Ready || scheduler.HasPendingPriorityOperations() || !scheduler.NoPrivateCallbacksGuest()) return "MAP_NAMED_FLEXIBLE_FRESH_CACHE_REFUSED";
 }
 DirectCpuMutation reservation;
 if(!reservation.Begin(selected,len,0,0,false)) return "MAP_NAMED_FLEXIBLE_RESERVATION_REFUSED";
 const auto before=g_virtual_ranges->SnapshotGuest();
 void* local=nullptr;
 // Unmap, zeroing and backing changes are already effects even if the native result is nonzero.
 effect_started=true;
 const auto result=MapFlexibleMemory(&local,len,prot,0,name);
 address=reinterpret_cast<uint64_t>(local);
 if(result || address!=selected || g_vm_generation!=generation+1 || g_flexible_memory->Available()!=available-len) {
  std::fprintf(stderr,"MAP_NAMED_FLEXIBLE_NATIVE result=%x address=%llx selected=%llx vm_before=%llu vm_after=%llu effect_started=1\n",uint32_t(result),(unsigned long long)address,(unsigned long long)selected,(unsigned long long)generation,(unsigned long long)g_vm_generation);
  return "MAP_NAMED_FLEXIBLE_NATIVE_INTEGRITY";
 }
 for(const auto& old:before) {
  std::vector<VirtualRanges::Range> span;
  if(!g_virtual_ranges->QuerySpan(old.start,old.size,&span)) return "MAP_NAMED_FLEXIBLE_OLD_REMOVED";
  for(const auto& r:span) if(r.type!=old.type || r.protection!=old.protection || r.memory_type!=old.memory_type || r.disallow_merge!=old.disallow_merge || std::memcmp(r.name,old.name,KERNEL_MAXIMUM_NAME_LENGTH)!=0 || r.offset!=(old.type==VirtualRangeType::Direct ? old.offset+r.start-old.start : old.offset)) return "MAP_NAMED_FLEXIBLE_OLD_CHANGED";
 }
 const auto after=g_virtual_ranges->SnapshotGuest();
 uint64_t new_bytes=0;
 for(const auto& r:after) {
  if(!Common::GuestMemory::Valid(r.start,r.size)) return "MAP_NAMED_FLEXIBLE_CATALOGUE_BOUNDS";
  uint64_t cursor=r.start; const auto end=r.start+r.size;
  const auto added=[&](uint64_t start,uint64_t stop) {
   if(start<selected || stop>selected+len || stop<start || stop-start>len-new_bytes) return false;
   new_bytes+=stop-start; return true;
  };
  for(const auto& old:before) {
   if(old.start+old.size<=cursor || old.start>=end) continue;
   if(cursor<old.start && !added(cursor,old.start)) return "MAP_NAMED_FLEXIBLE_EXTRA_RANGE";
   cursor=std::max(cursor,std::min(end,old.start+old.size));
  }
  if(cursor<end && !added(cursor,end)) return "MAP_NAMED_FLEXIBLE_EXTRA_RANGE";
 }
 if(new_bytes!=len) return "MAP_NAMED_FLEXIBLE_NEW_BYTES";
 std::vector<VirtualRanges::Range> span;
 if(!g_virtual_ranges->QuerySpan(selected,len,&span)) return "MAP_NAMED_FLEXIBLE_NEW_SPAN";
 for(const auto& r:span) if(r.type!=VirtualRangeType::Flexible || r.protection!=prot || r.offset || r.memory_type || r.disallow_merge || std::strcmp(r.name,name)!=0) return "MAP_NAMED_FLEXIBLE_NEW_RIGHTS";
 // Rights and name were proven on VirtualRanges above; the flexible table only carries backing.
 std::vector<FlexibleMemory::Mapping> blocks;
 {
  Common::LockGuard flexible(g_flexible_memory->GetMutex());
  const auto& mappings=g_flexible_memory->GetMappings();
  auto it=mappings.upper_bound(selected);
  if(it!=mappings.begin()) --it;
  for(;it!=mappings.end() && it->first<selected+len;++it) if(it->first+it->second.size>selected) blocks.push_back(it->second);
 }
 if(blocks.empty()) return "MAP_NAMED_FLEXIBLE_NEW_BACKING";
 uint64_t covered=selected;
 for(const auto& b:blocks) {
  if(b.vaddr!=covered || !b.size || b.size>selected+len-covered || !g_guest_address_space->BackingMatches(b.vaddr,b.size,b.backing_offset)) return "MAP_NAMED_FLEXIBLE_BACKING_CHANGED";
  covered+=b.size;
 }
 if(covered!=selected+len || !g_guest_address_space->HostReadProof(selected,len,true,true) || !LoaderHostReadWrite(selected,len)) return "MAP_NAMED_FLEXIBLE_HOST_RIGHTS";
 return nullptr;
}
#endif
const char* PrepareSetFlipMemory(std::span<const AgcSetFlipView> views) {
	return g_gpu_resources ? g_gpu_resources->PrepareSetFlipMemory(views) : nullptr;
}
// Views from UnmapLiveGuestViews: Prepare takes at most 4096 views and judges aliases within one call, so a batch never
// splits the views of one physical page.
const char* PrepareUnmapGuestViews(uint64_t address, uint64_t size, std::span<const AgcSetFlipView> views) {
	constexpr size_t limit = 4096;
	for (size_t first = 0; first < views.size();) {
		size_t last = std::min(views.size(), first + limit);
		while (last < views.size() && last > first && views[last].physical != UINT64_MAX && views[last].physical == views[last - 1].physical) --last;
		const char* error = last == first ? "MUNMAP_GUEST_VIEW_LIMIT" : PrepareSetFlipMemory(views.subspan(first, last - first));
		if (error != nullptr) {
			const std::string_view reason(error);
			if (reason == "AGC_SET_FLIP_RETRY_AUTHORITY") return error;
			std::fprintf(stderr, "MUNMAP_GUEST_GPU_PREPARE address=%llx size=%llx views=%zu batch=%zu reason=%s\n", (unsigned long long)address, (unsigned long long)size, views.size(), first, error);
			return reason == "AGC_SET_FLIP_IMAGE_READBACK_UNQUALIFIED" ? "MUNMAP_GUEST_IMAGE_GPU_DIRTY"
			       : reason == "AGC_SET_FLIP_ALIAS_GPU_DIRTY"          ? "MUNMAP_GUEST_ALIAS_GPU_DIRTY"
			       : reason == "MUNMAP_GUEST_VIEW_LIMIT"               ? error
			                                                           : "MUNMAP_GUEST_GPU_PREPARE";
		}
		first = last;
	}
	return nullptr;
}
const char* WithSetFlipCpuWrite(std::span<const AgcSetFlipView> views, const std::function<const char*()>& effect) {
	return g_gpu_resources ? g_gpu_resources->WithSetFlipCpuWrite(views,effect) : effect();
}
#endif
#if defined(KYTY_FEX_GUEST)
const char* SetVirtualRangeNameGuest(uint64_t address, uint64_t size, uint64_t name, bool (*read_byte)(uint64_t,char*), bool (*is_code)(uint64_t,uint64_t), bool allow_whole_direct_gpu) {
	std::lock_guard operation(g_memory_operation_mutex);
	struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore;
	if (!address || address>=Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-address || ((address|size)&0x3fff)) return "RANGE_FORMAT";
	if (!size) return "RANGE_EMPTY";
	std::vector<VirtualRanges::Range> ranges;
	if (!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&ranges)) return "RANGE_UNOWNED";
	bool gpu=false;
	for (const auto& range:ranges) {
		if (!IsCommittedRangeType(range.type)) return "RANGE_UNCOMMITTED";
		if (range.protection&(PROT_GPU_READ|PROT_GPU_WRITE)) {
			if (!allow_whole_direct_gpu || ranges.size()!=1 || range.type!=VirtualRangeType::Direct) return "GPU_RANGE_REFUSED";
			gpu=true;
		}
		if ((range.protection&PROT_CPU_EXEC) || is_code(range.start,range.size)) return "CODE_RANGE_REFUSED";
		if (range.type!=VirtualRangeType::Direct && range.type!=VirtualRangeType::Flexible && range.type!=VirtualRangeType::Stack) return "RANGE_PRIVATE";
		if (range.type==VirtualRangeType::Direct) for (const auto& alias:g_physical_memory->FindMappings(range.offset,range.size)) if ((alias.protection&PROT_CPU_EXEC) || is_code(alias.start,alias.size)) return "EXECUTABLE_ALIAS_REFUSED";
	}
	if (!name) return "NAME_NULL";
	char copy[KERNEL_MAXIMUM_NAME_LENGTH] {};
	for (size_t i=0;i<sizeof(copy);++i) {
		if (!Common::GuestMemory::Valid(name,i+1)) return "NAME_DOMAIN";
		std::vector<VirtualRanges::Range> source;
		if (!g_guest_address_space->Owns(name+i,1) || !g_virtual_ranges->QuerySpan(name+i,1,&source) || !IsCommittedRangeType(source.front().type)) return "NAME_UNOWNED";
		if (!(source.front().protection&PROT_CPU_READ) || !read_byte(name+i,&copy[i])) return "NAME_UNREADABLE";
		if (!copy[i]) {
			if (gpu) {
#if defined(KYTY_FEX_GUEST)
				Common::LockGuard physical(g_physical_memory->GetMutex());
#if defined(KYTY_FEX_GUEST)
				// The rename below drops guard clears; refuse before any effect rather than lose a recorded one.
				for (const auto& [vaddr, record]: g_physical_memory->GetMappings()) if (record.guard_cleared && VirtualRangesOverlap(address,size,vaddr,record.size)) return "GPU_GUARD_CLEARED";
#endif
#endif
				if (!g_virtual_ranges->RenameWholeDirect(address,size,copy)) return "GPU_RANGE_NOT_EXACT";
#if defined(KYTY_FEX_GUEST)
				g_physical_memory->RenameUnlocked(address,size,copy,{});
#endif
				return nullptr;
			}
#if defined(KYTY_FEX_GUEST)
			{
				// Any ordinary rename drops a recorded guard clear.
				Common::LockGuard physical(g_physical_memory->GetMutex());
				g_physical_memory->RenameUnlocked(address,size,copy,{});
			}
#endif
			g_virtual_ranges->Rename(address,size,copy);
			return nullptr;
		}
	}
	return "NAME_UNTERMINATED";
}
#endif
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
static unsigned g_mprotect_failure=UINT32_MAX;
void FailMprotectAfter(unsigned successful_segments) { g_mprotect_failure=successful_segments; }
bool MetadataConsistent(uint64_t address,uint64_t size) {
	std::lock_guard operation(g_memory_operation_mutex);
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges || !g_virtual_ranges->QuerySpan(address,size,&ranges)) return false;
	// Protections live only in VirtualRanges; there is no second per-view copy left to compare.
	for (const auto& range:ranges) {
		VirtualMemory::Mode mode;
		if (!DecodeMemoryProtection(range.protection,&mode)) return false;
	}
	return true;
}
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
static bool g_mprotect_rollback_failure=false;
static void (*g_mprotect_commit_hook)()=nullptr;
void FailMprotectRollback() { g_mprotect_rollback_failure=true; }
void MprotectCommitHook(void (*hook)()) { g_mprotect_commit_hook=hook; }
#endif
// Host rights and the range metadata diverged: stop while the exclusive memory operation is still held, so that no other
// thread reads the range. Unbuffered output: nothing is flushed or unwound.
[[noreturn]] static void MprotectRollbackFailed() {
	static constexpr char kMessage[]="STOP ROLLBACK_FAILED mutated=unknown native_entered=0\nPOISONED_EXIT child_resume=0 principal_resume=0 exclusion_held=1\n";
	(void)::write(2,kMessage,sizeof(kMessage)-1);
	std::_Exit(10);
}
static const char* MprotectTransaction(uint64_t address, uint64_t size, int prot, bool (*is_code)(uint64_t,uint64_t), int* result, [[maybe_unused]] bool child_excluded=false, bool elf_private=false) {
	std::lock_guard operation(g_memory_operation_mutex);
	struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore;
	*result=KERNEL_ERROR_EINVAL;
	if (!address || address>=Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-address || ((address|size)&0x3fff) || (uint32_t(prot)&~0x37u)) return nullptr;
	if ((prot&(PROT_GPU_READ|PROT_GPU_WRITE)) && !(elf_private && (prot==0x11 || prot==0x12))) return "GPU_FLAGS_REFUSED";
	if (!size) { *result=OK; return nullptr; }
	if (prot&PROT_CPU_EXEC) return "EXECUTABLE_TRANSITION_REFUSED";
	std::vector<VirtualRanges::Range> ranges;
	*result=KERNEL_ERROR_ENOMEM;
	if (!g_virtual_ranges || !g_guest_address_space || !g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&ranges)) return nullptr;
	for (const auto& range:ranges) if (!IsCommittedRangeType(range.type)) return nullptr;
	*result=KERNEL_ERROR_EACCES;
	for (const auto& range:ranges) {
		if ((range.protection&PROT_CPU_EXEC) || is_code(range.start,range.size)) return "CODE_RANGE_REFUSED";
		if (elf_private && (uint32_t(range.protection)&~0x13u)) return "ELF_OLD_RIGHTS_REFUSED";
		if (elf_private ? range.type!=VirtualRangeType::Code : (range.type!=VirtualRangeType::Direct && range.type!=VirtualRangeType::Flexible && range.type!=VirtualRangeType::Stack)) return nullptr;
		if (range.type==VirtualRangeType::Direct) for (const auto& alias:g_physical_memory->FindMappings(range.offset,range.size)) if ((alias.protection&PROT_CPU_EXEC) || is_code(alias.start,alias.size)) return "EXECUTABLE_ALIAS_REFUSED";
	}
	DirectCpuMutation mutation;
	if (DirectPm4ProtectionBusy(address,size,prot) || !mutation.Begin(address,size,0,0,false,false,HostReadRemoved(prot))) { *result=KERNEL_ERROR_EBUSY; return nullptr; }
#if defined(KYTY_FEX_TEST_HOOKS)
	g_direct_pm4_mutation_calls.fetch_add(1);
#endif
	g_gpu_unmaps.fetch_add(1); // protection change: retire memoized single views before the GPU invalidation
	if (!elf_private && g_gpu_resources) (void)g_gpu_resources->InvalidateMemory(address,size);
#if defined(KYTY_FEX_GUEST)
	VirtualRanges::ProtectionPlan prepared;
	if (elf_private) {
		prepared=g_virtual_ranges->PrepareProtection(address,size,prot);
	}
#else
	if (elf_private) return "ELF_PREREQUISITES_DISABLED";
#endif
	GuestAddressSpace::PrivateProtection private_protection(*g_guest_address_space,address,size,elf_private);
	if(elf_private && !private_protection.Valid()) return "ELF_PRIVATE_OWNERSHIP";
	struct HostSegment { uint64_t address,size; int protection; };
	std::vector<HostSegment> segments;
	const uint64_t host=Common::GuestMemory::HostAddress(address,size),end=host+size;
	for (uint64_t cursor=host;cursor<end;) {
		mach_vm_address_t start=cursor; mach_vm_size_t bytes=0;
		vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
		const auto status=mach_vm_region(mach_task_self(),&start,&bytes,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
		if (object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
		if (status!=KERN_SUCCESS || start>cursor || !bytes || bytes>UINT64_MAX-start || start+bytes<=cursor) { *result=KERNEL_ERROR_ENOMEM; return nullptr; }
		if (elf_private && (info.protection&VM_PROT_EXECUTE)) return "ELF_HOST_EXECUTABLE_REFUSED";
		const uint64_t stop=std::min(end,start+bytes);
		segments.push_back({cursor,stop-cursor,info.protection}); cursor=stop;
	}
	const int host_rights=(prot&(PROT_CPU_WRITE|PROT_GPU_WRITE)) ? PROT_READ|PROT_WRITE : ((prot&(PROT_CPU_READ|PROT_GPU_READ)) ? PROT_READ : PROT_NONE);
	const Common::VirtualMemory::HostChange host_change; // through the rollback below
	size_t changed=0;
	for (const auto& segment:segments) {
		int failure=0;
#if defined(KYTY_FEX_TEST_HOOKS)
		if (!g_mprotect_failure) { failure=ENOMEM; g_mprotect_failure=UINT32_MAX; }
		else if (g_mprotect_failure!=UINT32_MAX) --g_mprotect_failure;
#endif
		if (!failure && mprotect(reinterpret_cast<void*>(segment.address),segment.size,host_rights)) failure=errno;
		if (failure) {
			for (size_t i=0;i<changed;++i) {
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
				if (child_excluded && g_mprotect_rollback_failure) { private_protection.Unlock(); mutation.Poison(); return "ROLLBACK_FAILED"; }
#endif
				if (mprotect(reinterpret_cast<void*>(segments[i].address),segments[i].size,segments[i].protection)) MprotectRollbackFailed();
			}
			private_protection.Unlock();
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
			if (child_excluded && g_mprotect_commit_hook) { try { g_mprotect_commit_hook(); } catch (...) { mutation.Poison(); return "ROLLBACK_FAILED"; } }
#endif
			*result=failure==ENOMEM ? KERNEL_ERROR_ENOMEM : (failure==EINVAL ? KERNEL_ERROR_EINVAL : KERNEL_ERROR_EACCES);
			return nullptr;
		}
		++changed;
	}
	if(elf_private && host_rights==PROT_READ) private_protection.PublishRead();
	private_protection.Unlock();
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
	if (child_excluded && g_mprotect_commit_hook) { try { g_mprotect_commit_hook(); } catch (...) { mutation.Poison(); return "ROLLBACK_FAILED"; } }
#endif
#if defined(KYTY_FEX_GUEST)
	if (elf_private) { g_virtual_ranges->CommitProtection(prepared,address,size); *result=OK; return nullptr; }
#endif
	try {
		VirtualMemory::Mode mode;
		EXIT_IF(!DecodeMemoryProtection(prot,&mode));
#if defined(KYTY_FEX_GUEST)
		// Protections live only in VirtualRanges; a change still drops the guard provenance of direct views.
		for (const auto& range:ranges) if (range.type==VirtualRangeType::Direct) g_physical_memory->DropGuard(range.start,range.size);
#endif
		// This transaction only changes protection. PROT_NONE cannot introduce a new writer or alias.
		g_virtual_ranges->Protect(address,size,prot,prot==0);
		// The host rights just set replaced any page watch the GPU caches took after the invalidation above.
		RestoreGpuWatches(address,size,host_rights==PROT_NONE ? VirtualMemory::Mode::NoAccess : host_rights==PROT_READ ? VirtualMemory::Mode::Read : VirtualMemory::Mode::ReadWrite);
	} catch (...) {
		MprotectRollbackFailed();
	}
	*result=OK;
	return nullptr;
}
const char* MprotectGuest(uint64_t address,uint64_t size,int prot,bool (*is_code)(uint64_t,uint64_t),int* result) { return MprotectTransaction(address,size,prot,is_code,result); }
#include "memoryGuestProtect.inc.h"
#include "memoryRangeName.inc.h"
#include "memoryCreatePreflight.inc.h"
#include "memoryCreateVm.inc.h"
#include "memoryActiveCode.inc.h"
#endif

int KYTY_SYSV_ABI KernelMprotect(const void* addr, size_t len, int prot) {
	PRINT_NAME();
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	return ProtectMemory(addr, len, prot);
}

int KYTY_SYSV_ABI KernelMtypeprotect(const void* addr, size_t len, int type, int prot) {
	PRINT_NAME();
	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);
	LOGF("\t type = %d\n", type);
	return ProtectMemory(addr, len, prot);
}

int KYTY_SYSV_ABI KernelBatchMap2(KernelBatchMapEntry* entries, int num_entries,
                                  int* num_entries_out, int flags) {
	PRINT_NAME();
	if (MemCallerLog() && entries != nullptr) {
		for (int i = 0; i < num_entries; i++) {
			MEM_CALLER("batch_map", entries[i].length, entries[i].length, entries[i].offset,
			           static_cast<uint64_t>(entries[i].operation));
		}
	}

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t entries         = %p\n"
	     "\t num_entries     = %d\n"
	     "\t num_entries_out = %p\n"
	     "\t flags           = 0x%08" PRIx32 "\n",
	     static_cast<void*>(entries), num_entries, static_cast<void*>(num_entries_out),
	     static_cast<uint32_t>(flags));

	enum MemoryOpTypes {
		MAP_OP_MAP_DIRECT   = 0,
		MAP_OP_UNMAP        = 1,
		MAP_OP_PROTECT      = 2,
		MAP_OP_MAP_FLEXIBLE = 3,
		MAP_OP_TYPE_PROTECT = 4,
	};

	if (entries == nullptr || num_entries < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	// Fixed maps into plain reservations: their GPU unmaps (stale cache state over the reservation)
	// go to the GPU thread in one pass instead of one round trip each. Only spans reserved now: an
	// entry that fails or never runs leaves them reserved, as an unmap of their GPU state expects.
	constexpr int      GUEST_MAP_FIXED = 0x10;
	constexpr uint64_t PAGE_SIZE       = 0x4000;
	Graphics::RangeSet gpu_unmapped;
	if ((flags & GUEST_MAP_FIXED) != 0 && BatchUnmapEnabled()) {
		for (int i = 0; i < num_entries; i++) {
			const auto& entry = entries[i];
			if (entry.length == 0 || entry.operation < MAP_OP_MAP_DIRECT || entry.operation > MAP_OP_TYPE_PROTECT) {
				break;
			}
			const auto start = reinterpret_cast<uint64_t>(entry.start);
			if ((entry.operation == MAP_OP_MAP_DIRECT || entry.operation == MAP_OP_MAP_FLEXIBLE) && start != 0 &&
			    ((start | entry.length) & (PAGE_SIZE - 1u)) == 0 && IsGpuAddressRange(start, entry.length) &&
			    IsReservedSpan(start, entry.length)) {
				gpu_unmapped.Add(start, entry.length);
			}
		}
	}
	struct BatchScope {
		BatchScope(Graphics::RangeSet* set, size_t ranges): ranges(ranges) {
			g_batch_gpu_unmapped = set;
			g_batch_gpu_skipped  = 0;
		}
		~BatchScope() {
			g_batch_gpu_unmapped = nullptr;
			if (ranges != 0 && g_gpu_resources != nullptr) {
				Graphics::RenderContext::NoteUnmapBatch(ranges, g_batch_gpu_skipped);
			}
		}
		KYTY_CLASS_NO_COPY(BatchScope);
		size_t ranges;
	} batch_scope(&gpu_unmapped, UnmapGpuRangeBatch(gpu_unmapped));

	int processed = 0;

	for (int i = 0; i < num_entries; i++, processed++) {
		auto* entry = &entries[i];

		LOGF("\t [%d] start = %p, offset = 0x%016" PRIx64 ", length = 0x%016" PRIx64
		     ", prot = 0x%02" PRIx32 ", type = 0x%02" PRIx32 ", op = %d\n",
		     i, entry->start, entry->offset, entry->length,
		     static_cast<uint32_t>(entry->protection), static_cast<uint32_t>(entry->type),
		     entry->operation);

		if (entry->length == 0 || entry->operation < MAP_OP_MAP_DIRECT ||
		    entry->operation > MAP_OP_TYPE_PROTECT) {
			break;
		}

		int result = OK;
		switch (entry->operation) {
			case MAP_OP_MAP_DIRECT:
				result = MapDirectMemory(&entry->start, entry->length, entry->protection, flags,
				                         static_cast<int64_t>(entry->offset), 0, "anon");
				break;
			case MAP_OP_UNMAP:
				result = UnmapMemory(reinterpret_cast<uint64_t>(entry->start), entry->length);
				break;
			case MAP_OP_PROTECT:
			case MAP_OP_TYPE_PROTECT:
				result = ProtectMemory(entry->start, entry->length, entry->protection);
				break;
			case MAP_OP_MAP_FLEXIBLE:
				result = MapFlexibleMemory(&entry->start, entry->length, entry->protection, flags,
				                           "anon");
				break;
			default: result = KERNEL_ERROR_EINVAL; break;
		}

		if (result != OK) {
			if (num_entries_out != nullptr) {
				*num_entries_out = processed;
			}
			return result;
		}
	}

	if (num_entries_out != nullptr) {
		*num_entries_out = processed;
	}

	return (processed == num_entries ? OK : KERNEL_ERROR_EINVAL);
}

int KYTY_SYSV_ABI KernelBatchMap(KernelBatchMapEntry* entries, int num_entries,
                                 int* num_entries_out) {
	constexpr int GUEST_MAP_FIXED = 0x10;
	return KernelBatchMap2(entries, num_entries, num_entries_out, GUEST_MAP_FIXED);
}

static bool IsAligned(uint64_t value, uint64_t alignment) {
	return alignment == 0 || (value & (alignment - 1u)) == 0;
}

static void MemoryPoolSubtractCommitted(uint64_t len) {
	// Writers are serialized by g_memory_operation_mutex; debug stats read without that lock.
	const auto current = g_memory_pool_committed.load(std::memory_order_relaxed);
	EXIT_IF(len > current);
	g_memory_pool_committed.store(current - len, std::memory_order_relaxed);
}

int KYTY_SYSV_ABI KernelMemoryPoolExpand(int64_t search_start, int64_t search_end, size_t len,
                                         size_t alignment, int64_t* phys_addr_out) {
	PRINT_NAME();
	MEM_CALLER("pool_expand", len, len, alignment, static_cast<uint64_t>(search_start));

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	constexpr uint64_t POOL_PAGE_SIZE = 0x10000;
	if (search_start < 0 || search_end <= search_start || len == 0 ||
	    (len & (POOL_PAGE_SIZE - 1u)) != 0 || phys_addr_out == nullptr ||
	    (alignment != 0 &&
	     (!std::has_single_bit(alignment) || (alignment & (POOL_PAGE_SIZE - 1u)) != 0))) {
		return KERNEL_ERROR_EINVAL;
	}
	if (static_cast<uint64_t>(search_end - search_start) < len) {
		return KERNEL_ERROR_ENOMEM;
	}

	const auto effective_alignment = (alignment != 0 ? alignment : POOL_PAGE_SIZE);
	uint64_t   phys_addr           = 0;
	if (!g_physical_memory->Alloc(static_cast<uint64_t>(search_start),
	                              static_cast<uint64_t>(search_end), len, effective_alignment,
	                              &phys_addr, 0, PhysicalMemory::AllocationKind::Pooled)) {
		return KERNEL_ERROR_ENOMEM;
	}

	g_pooled_memory->Expand(phys_addr, len);
	*phys_addr_out = static_cast<int64_t>(phys_addr);

	LOGF("\t search_start = 0x%016" PRIx64 "\n"
	     "\t search_end   = 0x%016" PRIx64 "\n"
	     "\t len          = 0x%016" PRIx64 "\n"
	     "\t alignment    = 0x%016" PRIx64 "\n"
	     "\t phys_addr    = 0x%016" PRIx64 "\n",
	     search_start, search_end, static_cast<uint64_t>(len), static_cast<uint64_t>(alignment),
	     phys_addr);
	return OK;
}

int KYTY_SYSV_ABI KernelMemoryPoolReserve(void* addr_in, size_t len, size_t alignment, int flags,
                                          void** addr_out) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t addr_in   = 0x%016" PRIx64 "\n"
	     "\t len       = 0x%016" PRIx64 "\n"
	     "\t alignment = 0x%016" PRIx64 "\n"
	     "\t flags     = 0x%08" PRIx32 "\n"
	     "\t addr_out  = %p\n",
	     reinterpret_cast<uint64_t>(addr_in), static_cast<uint64_t>(len),
	     static_cast<uint64_t>(alignment), static_cast<uint32_t>(flags),
	     static_cast<void*>(addr_out));

	constexpr uint64_t POOL_RESERVE_ALIGNMENT = 0x200000;

	if (addr_out == nullptr || len == 0 || !IsAligned(len, POOL_RESERVE_ALIGNMENT)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (alignment != 0 &&
	    (!std::has_single_bit(alignment) || !IsAligned(alignment, POOL_RESERVE_ALIGNMENT))) {
		return KERNEL_ERROR_EINVAL;
	}

	void*      out_addr          = addr_in;
	const auto reserve_alignment = (alignment != 0 ? alignment : POOL_RESERVE_ALIGNMENT);
	const int  ret = KernelReserveVirtualRange(&out_addr, len, flags, reserve_alignment);
	if (ret == OK) {
		// The reservation may merge with a neighboring one, so only its own span changes type.
		EXIT_IF(!g_virtual_ranges->ReplaceSpan(reinterpret_cast<uint64_t>(out_addr), len,
		                                       VirtualRangeType::Reserved, 0, 0, 0,
		                                       VirtualRangeType::PoolReserved, "anon"));
		*addr_out = out_addr;
		LOGF("\t out_addr  = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(out_addr));
	}

	return ret;
}

int KYTY_SYSV_ABI KernelMemoryPoolCommit(void* addr, size_t len, int type, int prot, int flags) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t addr  = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n"
	     "\t type  = 0x%08" PRIx32 "\n"
	     "\t prot  = 0x%08" PRIx32 "\n"
	     "\t flags = 0x%08" PRIx32 "\n",
	     reinterpret_cast<uint64_t>(addr), static_cast<uint64_t>(len), static_cast<uint32_t>(type),
	     static_cast<uint32_t>(prot), static_cast<uint32_t>(flags));

	constexpr uint64_t POOL_COMMIT_ALIGNMENT = 0x10000;
	constexpr int      PROT_CPU_EXEC         = 0x04;

	const auto vaddr = reinterpret_cast<uint64_t>(addr);
	if (addr == nullptr || len == 0 || !IsAligned(len, POOL_COMMIT_ALIGNMENT) ||
	    !IsAligned(vaddr, POOL_COMMIT_ALIGNMENT) || (prot & PROT_CPU_EXEC) != 0) {
		return KERNEL_ERROR_EINVAL;
	}

	VirtualMemory::Mode mode     = VirtualMemory::Mode::NoAccess;

	if (!DecodeMemoryProtection(prot, &mode)) {
		return KERNEL_ERROR_EINVAL;
	}

	DirectCpuMutation mutation;
	if (DirectPm4UnmapBusy(vaddr,len) || !mutation.Begin(vaddr,len)) return KERNEL_ERROR_EBUSY;
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges->QuerySpan(vaddr, len, &ranges) ||
	    std::any_of(ranges.begin(), ranges.end(),
	                [](const auto& range) { return !IsPooledRangeType(range.type); })) {
		return KERNEL_ERROR_EINVAL;
	}
	if (std::any_of(ranges.begin(), ranges.end(),
	                [](const auto& range) { return range.type == VirtualRangeType::Pooled; })) {
		return KERNEL_ERROR_EBUSY;
	}

	std::vector<PooledMemory::Mapping> mappings;
	if (!g_pooled_memory->Allocate(vaddr, len, &mappings)) {
		return KERNEL_ERROR_ENOMEM;
	}

	// Validation precedes the first backing map; failing after it is an emulator fault.
	for (const auto& mapping: mappings) {
		auto failure_reason = GuestBackingStore::FailureReason::None;
		if (!g_guest_address_space->MapBacking(mapping.vaddr, mapping.size, mapping.phys_addr, mode,
		                                       &failure_reason)) {
			EXIT("failed to map pooled memory: %s\n",
			     GuestBackingStore::GetFailureReasonName(failure_reason));
		}
	}
	for (const auto& range: ranges) {
		EXIT_IF(!g_virtual_ranges->ReplaceSpan(range.start, range.size,
		                                       VirtualRangeType::PoolReserved, 0, prot, type,
		                                       VirtualRangeType::Pooled, range.name));
	}

	MapGpuRange(vaddr, len);

	if (g_alloc_callback != nullptr) {
		g_alloc_callback(vaddr, len);
	}

	g_memory_pool_committed.fetch_add(len, std::memory_order_relaxed);

	return OK;
}

int KYTY_SYSV_ABI KernelMemoryPoolDecommit(void* addr, size_t len, int flags) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	LOGF("\t addr  = 0x%016" PRIx64 "\n"
	     "\t len   = 0x%016" PRIx64 "\n"
	     "\t flags = 0x%08" PRIx32 "\n",
	     reinterpret_cast<uint64_t>(addr), static_cast<uint64_t>(len),
	     static_cast<uint32_t>(flags));

	constexpr uint64_t POOL_COMMIT_ALIGNMENT = 0x10000;

	if (addr == nullptr || len == 0 || !IsAligned(len, POOL_COMMIT_ALIGNMENT)) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto vaddr = reinterpret_cast<uint64_t>(addr);
	if (!IsAligned(vaddr, POOL_COMMIT_ALIGNMENT) || UINT64_MAX - vaddr < len) {
		return KERNEL_ERROR_EINVAL;
	}
	DirectCpuMutation mutation;
	if (DirectPm4UnmapBusy(vaddr,len) || !mutation.Begin(vaddr,len)) return KERNEL_ERROR_EBUSY;
	std::vector<VirtualRanges::Range> ranges;
	if (!g_virtual_ranges->QuerySpan(vaddr, len, &ranges) ||
	    std::any_of(ranges.begin(), ranges.end(),
	                [](const auto& range) { return !IsPooledRangeType(range.type); })) {
		return KERNEL_ERROR_EACCES;
	}

	UnmapGpuRanges(ranges);
	for (const auto& range: ranges) {
		if (range.type == VirtualRangeType::Pooled) {
			UnmapMemoryOwner(range, true);
		}
	}
	return OK;
}

int KYTY_SYSV_ABI KernelMemoryPoolBatch(const KernelMemoryPoolBatchEntry* entries, int num_entries,
                                        int* num_entries_out, int flags) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	if (entries == nullptr || num_entries < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	enum MemoryPoolOp {
		POOL_OP_COMMIT       = 1,
		POOL_OP_DECOMMIT     = 2,
		POOL_OP_PROTECT      = 3,
		POOL_OP_TYPE_PROTECT = 4,
		POOL_OP_MOVE         = 5,
	};

	int processed = 0;
	int result    = OK;

	for (int i = 0; i < num_entries; i++, processed++) {
		const auto& entry = entries[i];
		switch (entry.op) {
			case POOL_OP_COMMIT:
				result = KernelMemoryPoolCommit(entry.commit.addr, entry.commit.len,
				                                entry.commit.type, entry.commit.prot, entry.flags);
				break;
			case POOL_OP_DECOMMIT:
				result =
				    KernelMemoryPoolDecommit(entry.decommit.addr, entry.decommit.len, entry.flags);
				break;
			case POOL_OP_PROTECT:
				result = KernelMprotect(entry.protect.addr, entry.protect.len, entry.protect.prot);
				break;
			case POOL_OP_TYPE_PROTECT:
				result = KernelMtypeprotect(entry.type_protect.addr, entry.type_protect.len,
				                            entry.type_protect.type, entry.type_protect.prot);
				break;
			case POOL_OP_MOVE:
			default: result = KERNEL_ERROR_EINVAL; break;
		}

		if (result != OK) {
			break;
		}
	}

	if (num_entries_out != nullptr) {
		*num_entries_out = processed;
	}

	(void)flags;
	return result;
}

int KYTY_SYSV_ABI KernelMemoryPoolGetBlockStats(KernelMemoryPoolBlockStats* output,
                                                size_t                      output_size) {
	PRINT_NAME();

	std::lock_guard<OperationMutex> memory_operation_lock(g_memory_operation_mutex);

	if (output == nullptr && output_size != 0) {
		return KERNEL_ERROR_EFAULT;
	}

	KernelMemoryPoolBlockStats stats {};
	constexpr uint64_t         BLOCK_SIZE = 0x10000;
	const uint64_t             committed  = g_memory_pool_committed.load(std::memory_order_relaxed);
	const uint64_t available = (g_pooled_memory != nullptr ? g_pooled_memory->Available() : 0);

	stats.available_flushed_blocks = static_cast<int32_t>(available / BLOCK_SIZE);
	stats.available_cached_blocks  = 0;
	stats.allocated_flushed_blocks = static_cast<int32_t>(committed / BLOCK_SIZE);
	stats.allocated_cached_blocks  = 0;

	const auto copy_size = std::min(output_size, sizeof(stats));
	if (copy_size != 0) {
		std::memcpy(output, &stats, copy_size);
	}

	return OK;
}

DebugStats GetDebugStats() {
	DebugStats stats;
	stats.direct_total       = PhysicalMemory::Size();
	stats.flexible_total     = FlexibleMemory::Size();
	stats.pool_committed     = g_memory_pool_committed.load(std::memory_order_relaxed);
	stats.cpu_page_entries_total = g_cpu_table_memory / MAPPING_TABLE_SIZE;
	stats.gpu_page_entries_total = g_gpu_table_memory / MAPPING_TABLE_SIZE;
	if (g_physical_memory != nullptr) {
		Common::LockGuard lock(g_physical_memory->GetMutex());
		for (const auto& [start, block]: g_physical_memory->GetPhysicalBlocks()) {
			switch (block.kind) {
				case PhysicalMemory::AllocationKind::Direct:
					stats.direct_allocated += block.size;
					break;
				case PhysicalMemory::AllocationKind::Pooled:
					stats.pooled_allocated += block.size;
					break;
				case PhysicalMemory::AllocationKind::Automatic:
					stats.automatic_allocated += block.size;
					break;
			}
		}
		for (const auto& [vaddr, mapping]: g_physical_memory->GetMappings()) {
			stats.direct_mapped += mapping.size;
		}
	}
	if (g_flexible_memory != nullptr) {
		stats.flexible_used = stats.flexible_total - g_flexible_memory->Available();
	}
	if (g_virtual_ranges != nullptr) {
		const auto tables      = g_virtual_ranges->CountPageTables();
		stats.cpu_page_entries = tables.cpu;
		stats.gpu_page_entries = tables.gpu;
	}
	return stats;
}

} // namespace Libs::LibKernel::Memory
