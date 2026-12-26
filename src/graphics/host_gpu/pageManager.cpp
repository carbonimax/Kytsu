#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/guestStacks.h"
#include "graphics/host_gpu/memTrackProf.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/guestMemory.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <xmmintrin.h>
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Libs::Graphics {
namespace {

constexpr uint64_t PAGE_SIZE    = TRACKER_PAGE_SIZE;
constexpr uint64_t REGION_SIZE  = TRACKER_REGION_SIZE;
constexpr uint64_t ADDRESS_SIZE = TRACKER_ADDRESS_SIZE;
constexpr uint64_t REGION_COUNT = ADDRESS_SIZE / REGION_SIZE;

constexpr uint64_t REGION_PAGES = REGION_SIZE / PAGE_SIZE;
constexpr uint64_t ScopeWaiting = 1;
constexpr uint64_t ScopeRestored = 2;
constexpr uint64_t ScopeLoad = 4;
constexpr uint64_t ScopeStore = 8;
constexpr uint64_t ScopeAccess = ScopeLoad | ScopeStore;
constexpr uint64_t ScopeState = ScopeWaiting | ScopeRestored | ScopeAccess;
static_assert(std::atomic<uint64_t>::is_always_lock_free);

uint64_t ScopeCpuAccess(Common::VirtualMemory::Mode mode) noexcept {
 using Mode=Common::VirtualMemory::Mode;
 return ((unsigned(mode)&unsigned(Mode::ReadWrite)) ? ScopeLoad : 0) |
        ((unsigned(mode)&unsigned(Mode::Write)) ? ScopeStore : 0);
}

[[noreturn]] void Fatal(const char* format, ...) {
	std::fputs("PageManager fatal: ", stderr);
	va_list args;
	va_start(args, format);
	std::vfprintf(stderr, format, args);
	va_end(args);
	std::fputc('\n', stderr);
	std::fflush(stderr);
	std::_Exit(322);
}

class SpinGuard final {
public:
	explicit SpinGuard(std::atomic_flag& lock): m_lock(lock) {
		while (m_lock.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(_M_X64)
			_mm_pause();
#elif defined(_M_ARM64)
			__yield();
#elif defined(__aarch64__)
			asm volatile("yield");
#endif
		}
	}
	~SpinGuard() { m_lock.clear(std::memory_order_release); }
	KYTY_CLASS_NO_COPY(SpinGuard);

private:
	std::atomic_flag& m_lock;
};

struct DeferredSpan {
	void*                       impl; // PageManager::Impl
	uint64_t                    begin;
	uint64_t                    end;
	Common::VirtualMemory::Mode mode;
};

// Per thread: whether this thread defers the protections of its capture scopes, and the flush state.
struct DeferredProtect {
	bool                      active   = false;
	bool                      capture  = false;
	bool                      written  = false; // the capture records GPU-ownership protections
	bool                      applying = false; // inside FlushDeferredProtect: protect at once
	bool                      applying_written = false;
	std::vector<DeferredSpan> scratch;
};

thread_local DeferredProtect t_deferred;

// Recorded spans, shared by the deferring threads (the GPU thread and the command-processor back
// thread take turns; either may flush what the other recorded). Taken inside a region lock, never
// the other way round. GPU-ownership protections of written synchronizations have their own list,
// also applied before the next command packet (FlushWrittenProtect).
std::atomic_flag          g_deferred_lock = ATOMIC_FLAG_INIT;
std::vector<DeferredSpan> g_deferred_spans;
std::atomic<bool>         g_deferred_any {false};
std::vector<DeferredSpan> g_written_spans;
std::atomic<bool>         g_written_any {false};
// KYTY_PERF_STATS: protections recorded in the written list, and host calls their flushes made.
std::atomic<uint64_t> g_written_recorded {0};
std::atomic<uint64_t> g_written_calls {0};

// KYTY_REPROTECT_BATCH=2: after a flush, the host protection of every page it was asked to protect
// is read back (VirtualQuery) and compared with the page state.
std::atomic<bool>     g_verify_deferred {false};
std::atomic<uint64_t> g_verify_checked {0};
std::atomic<uint64_t> g_verify_mismatch {0};

void ValidateRange(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		Fatal("invalid range vaddr=0x%016" PRIx64 ", size=0x%016" PRIx64, vaddr, size);
	}
}

} // namespace

struct PageManager::Impl {
	struct PageState {
		// Many small textures can share one guest page; a byte-sized counter overflows
		// once more than 255 images are registered in the same page.
		uint16_t write_watchers  = 0;
		uint8_t  access_watchers = 0;
		uint8_t  guest_compute_scope : 1 = 0;
		uint8_t  guest_compute_writes : 1 = 0;
		uint8_t  cpu_permissions : 3 = 3;
		uint8_t  cpu_permissions_valid : 1 = 0;

		// `guest`: the protection the guest set; watches only take access away from it.
		[[nodiscard]] Common::VirtualMemory::Mode
		Perms(Common::VirtualMemory::Mode guest = Common::VirtualMemory::Mode::ReadWrite) const noexcept {
			using Common::VirtualMemory::Mode;
			if ((guest_compute_scope && guest_compute_writes) || access_watchers != 0) {
				return Mode::NoAccess;
			}
			if (guest_compute_scope) {
				// Host mappings with CPU write permission are already readable.
				return (cpu_permissions & 3u) != 0 ? Mode::Read : Mode::NoAccess;
			}
			if (cpu_permissions_valid) {
				return static_cast<Mode>(write_watchers != 0 ? cpu_permissions & 1u : cpu_permissions);
			}
			if (write_watchers != 0) {
				return static_cast<Mode>(static_cast<uint32_t>(guest) & ~static_cast<uint32_t>(Mode::Write));
			}
			return guest;
		}

  bool CanGuestComputeScope() const noexcept { return !access_watchers && !guest_compute_scope; }
  // A CPU-writable mapping is host-readable (DecodeMemoryProtection): a Write-only mask would leave a write-watched page
  // NoAccess after the scope, with no ticket, which a read fault's publication cannot lift (bridge=load:still_protected).
  void SetGuestComputeScope(bool enabled,Common::VirtualMemory::Mode cpu,bool gpu_may_write) { EXIT_IF(bool(guest_compute_scope)==enabled);guest_compute_scope=enabled;guest_compute_writes=enabled && gpu_may_write;SetCpuPermissions(cpu); }
  void SetCpuPermissions(Common::VirtualMemory::Mode cpu) noexcept { cpu_permissions=(static_cast<uint32_t>(cpu)|((static_cast<uint32_t>(cpu)&2u)>>1))&7u;cpu_permissions_valid=true; }
  void ClearCpuMaskIfUnwatched() noexcept { if(!guest_compute_scope && !write_watchers && !access_watchers) cpu_permissions_valid=false; }
		template <int delta, bool is_read>
		uint32_t AddDelta(uint64_t address) {
			static_assert(delta >= -1 && delta <= 1);
			if constexpr (is_read) {
				if constexpr (delta == 1) {
					if (access_watchers == UINT8_MAX) {
						Fatal("read-watcher overflow at 0x%016" PRIx64, address);
					}
					return ++access_watchers;
				} else if constexpr (delta == -1) {
					if (access_watchers == 0) {
						Fatal("read-watcher underflow at 0x%016" PRIx64, address);
					}
					return --access_watchers;
				} else {
					return access_watchers;
				}
			} else {
				if constexpr (delta == 1) {
					if (write_watchers == UINT16_MAX) {
						Fatal("write-watcher overflow at 0x%016" PRIx64, address);
					}
					return ++write_watchers;
				} else if constexpr (delta == -1) {
					if (write_watchers == 0) {
						Fatal("write-watcher underflow at 0x%016" PRIx64, address);
					}
					return --write_watchers;
				} else {
					return write_watchers;
				}
			}
		}
	};
	static_assert(sizeof(PageState) == 4);

	struct Region {
		std::atomic_flag                    lock = ATOMIC_FLAG_INIT;
		std::array<PageState, REGION_PAGES> pages;
		std::array<std::atomic<uint64_t>, REGION_PAGES> scope_retry {};
	};

	Impl() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		SYSTEM_INFO info {};
		GetSystemInfo(&info);
		if (info.dwPageSize != PAGE_SIZE) {
			Fatal("unsupported host page size 0x%08" PRIx32,
			      static_cast<uint32_t>(info.dwPageSize));
		}
#elif defined(__APPLE__)
		// Reject a host whose protection granule differs from the tracker.
		if (static_cast<uint64_t>(getpagesize()) != PAGE_SIZE) {
			Fatal("unsupported host page size 0x%08" PRIx32, static_cast<uint32_t>(getpagesize()));
		}
#else
		const auto host_page_size = ::sysconf(_SC_PAGESIZE);
		if (host_page_size < 0 || static_cast<uint64_t>(host_page_size) != PAGE_SIZE) {
			Fatal("unsupported host page size %ld", static_cast<long>(host_page_size));
		}
#endif
		regions = std::make_unique<std::atomic<Region*>[]>(REGION_COUNT);
	}

	~Impl() {
		for (uint64_t index = 0; index < REGION_COUNT; index++) {
			auto* region = regions[index].load(std::memory_order_relaxed);
			if (region == nullptr) continue;
			SpinGuard lock(region->lock);
			for (uint64_t i = 0; i < REGION_PAGES; i++) {
				const auto& page = region->pages[i];
				if (page.write_watchers != 0 || page.access_watchers != 0 || page.guest_compute_scope) {
					Fatal("destroyed with live page state at 0x%016" PRIx64 " (write %u, access %u, scope %u)",
					      index * REGION_SIZE + i * PAGE_SIZE, static_cast<unsigned>(page.write_watchers),
					      static_cast<unsigned>(page.access_watchers), static_cast<unsigned>(page.guest_compute_scope));
				}
			}
		}
	}

	Region* FindRegion(uint64_t vaddr) const noexcept {
		return regions[vaddr / REGION_SIZE].load(std::memory_order_acquire);
	}

	Region* GetOrCreateRegion(uint64_t vaddr) {
		const auto index = vaddr / REGION_SIZE;
		if (auto* region = regions[index].load(std::memory_order_acquire); region != nullptr) {
			return region;
		}
		std::lock_guard lock(region_mutex);
		if (auto* region = regions[index].load(std::memory_order_acquire); region != nullptr) {
			return region;
		}
		auto  region = std::make_unique<Region>();
		auto* ptr    = region.get();
		region_storage.push_back(std::move(region));
		regions[index].store(ptr, std::memory_order_release);
		return ptr;
	}

	void Protect(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode, const char* source) noexcept {
		if (t_deferred.capture && t_deferred.active && !t_deferred.applying &&
		    mode != Common::VirtualMemory::Mode::ReadWrite) [[unlikely]] {
			SpinGuard lock(g_deferred_lock);
			auto&     spans = t_deferred.written ? g_written_spans : g_deferred_spans;
			if (!spans.empty() && spans.back().impl == this && spans.back().mode == mode &&
			    spans.back().end == vaddr) {
				spans.back().end = vaddr + size;
			} else {
				spans.push_back({this, vaddr, vaddr + size, mode});
			}
			if (t_deferred.written) {
				g_written_recorded.fetch_add(1, std::memory_order_relaxed);
				g_written_any.store(true, std::memory_order_relaxed);
			} else {
				g_deferred_any.store(true, std::memory_order_relaxed);
			}
			return;
		}
		if (t_deferred.applying_written) {
			g_written_calls.fetch_add(1, std::memory_order_relaxed);
		}
		ForEachOutsideStacks(vaddr, size, mode, [source](uint64_t begin, uint64_t bytes, Common::VirtualMemory::Mode m) {
			const auto start = MemTrackProf::Enabled() ? MemTrackProf::NowNs() : 0;
			if (!Libs::LibKernel::Memory::ProtectGuestHostMemory(begin, bytes, m, source)) {
				Fatal("address-space protection failed at 0x%016" PRIx64 ", mode=0x%08" PRIx32, begin,
				      static_cast<uint32_t>(m));
			}
			if (start != 0) {
				MemTrackProf::NoteProtect(m == Common::VirtualMemory::Mode::NoAccess ? MemTrackProf::Prot::NoAccess
				                          : m == Common::VirtualMemory::Mode::Read  ? MemTrackProf::Prot::Read
				                                                                    : MemTrackProf::Prot::ReadWrite,
				                          bytes, MemTrackProf::NowNs() - start);
			}
		});
	}

	// Applies `protect` to [vaddr, vaddr + size) except the pages of live guest stacks, which keep
	// their access (GuestStacks): Windows writes a fault's exception frame on the faulting stack.
	template <typename F>
	static void ForEachOutsideStacks(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode, F&& protect) {
		if (mode == Common::VirtualMemory::Mode::ReadWrite || !GuestStacks::MaybeHit(vaddr, size)) [[likely]] {
			protect(vaddr, size, mode);
			return;
		}
		const auto end = vaddr + size;
		for (auto at = vaddr; at < end;) {
			uint64_t skip_begin = end, skip_end = end;
			if (!GuestStacks::SkipLive(at, end, mode == Common::VirtualMemory::Mode::NoAccess, &skip_begin,
			                           &skip_end)) {
				skip_begin = skip_end = end;
			}
			if (skip_begin > at) {
				protect(at, skip_begin - at, mode);
			}
			at = skip_end;
		}
	}

	template <bool track, bool is_read, bool masked>
	void UpdateRegionWatchers(Region& region, uint64_t base_addr, size_t first, size_t last,
	                          const RegionBits* mask = nullptr) {
		SpinGuard lock(region.lock);
		auto      perms                 = region.pages[first].Perms();
		uint64_t  range_begin           = 0;
		uint64_t  range_bytes           = 0;
		uint64_t  potential_range_bytes = 0;

		const auto release_pending = [&] {
			if (range_bytes != 0) {
				Protect(base_addr + range_begin * PAGE_SIZE, range_bytes, perms, is_read ? "access_watch" : "write_watch");
				range_bytes           = 0;
				potential_range_bytes = 0;
			}
		};

		constexpr int delta = track ? 1 : -1;
		for (size_t page_index = first; page_index < last; page_index++) {
			auto&      page    = region.pages[page_index];
			const auto address = base_addr + page_index * PAGE_SIZE;
			const bool update  = !masked || mask->Get(page_index);

			const auto old_perms = page.Perms();
			const auto new_count = update ? page.AddDelta<delta, is_read>(address)
			                              : page.AddDelta<0, is_read>(address);
			const auto new_perms = page.Perms();

			if (new_perms != perms) [[unlikely]] {
				release_pending();
				perms = new_perms;
			} else if (range_bytes != 0) {
				potential_range_bytes += PAGE_SIZE;
			}

			if (!update) {
				continue;
			}

			const bool watcher_edge = (track && new_count == 1) || (!track && new_count == 0);
			if (watcher_edge && old_perms != new_perms) {
				if constexpr (track) {
					auto& stamp = region.scope_retry[page_index];
					const auto previous = stamp.load(std::memory_order_relaxed);
					const auto accesses = previous & ScopeCpuAccess(new_perms);
					if ((previous & ScopeRestored) && accesses != (previous & ScopeAccess)) {
						stamp.store((previous & ~ScopeState) | (accesses ? ScopeRestored | accesses : 0), std::memory_order_release);
					}
				}
				if (range_bytes == 0) {
					range_begin           = page_index;
					potential_range_bytes = PAGE_SIZE;
				}
				range_bytes = potential_range_bytes;
			}
		}

		release_pending();
  if(!t_deferred.capture || !t_deferred.active) for(size_t at=first;at<last;++at) region.pages[at].ClearCpuMaskIfUnwatched();
	}

	// Applies `mode` to the pages of [begin, end) whose state asks for it (KYTY_PROTECT_COALESCE).
	void ApplyDeferred(uint64_t begin, uint64_t end, Common::VirtualMemory::Mode mode) noexcept {
		for (auto chunk_begin = begin; chunk_begin < end;) {
			const auto chunk_end   = std::min(end, Common::AlignUp(chunk_begin + 1, REGION_SIZE));
			const auto region_base = Common::AlignDown(chunk_begin, REGION_SIZE);
			auto*      region      = FindRegion(chunk_begin);
			if (region != nullptr) {
				const auto first = static_cast<size_t>((chunk_begin - region_base) / PAGE_SIZE);
				const auto last  = static_cast<size_t>((chunk_end - region_base) / PAGE_SIZE);
				SpinGuard  lock(region->lock);
				size_t     run = last;
				for (size_t page = first; page <= last; page++) {
					const bool wanted = page < last && region->pages[page].Perms() == mode;
					if (wanted && run == last) {
						run = page;
					} else if (!wanted && run != last) {
						Protect(region_base + run * PAGE_SIZE, (page - run) * PAGE_SIZE, mode, "deferred");
      if(!t_deferred.capture || !t_deferred.active) for(auto at=run;at<page;++at) region->pages[at].ClearCpuMaskIfUnwatched();
						run = last;
					}
				}
				if (g_verify_deferred.load(std::memory_order_relaxed)) [[unlikely]] {
					VerifyDeferred(*region, region_base, first, last);
				}
			}
			chunk_begin = chunk_end;
		}
	}

	// KYTY_REPROTECT_BATCH=2 (region lock held): every page of [first, last) whose state asks for a
	// protection must not be writable on the host once the flush applied it.
	static void VerifyDeferred(const Region& region, uint64_t region_base, size_t first,
	                           size_t last) noexcept {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		for (size_t page = first; page < last; page++) {
			const auto perms = region.pages[page].Perms();
			if (perms == Common::VirtualMemory::Mode::ReadWrite) {
				continue;
			}
			const auto               address = region_base + page * PAGE_SIZE;
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == 0) {
				continue;
			}
			g_verify_checked.fetch_add(1, std::memory_order_relaxed);
			const auto protect  = info.Protect & 0xffu;
			const bool writable = protect == PAGE_READWRITE || protect == PAGE_WRITECOPY ||
			                      protect == PAGE_EXECUTE_READWRITE ||
			                      protect == PAGE_EXECUTE_WRITECOPY;
			const bool readable = protect != PAGE_NOACCESS;
			const bool bad = writable || (perms == Common::VirtualMemory::Mode::NoAccess && readable);
			if (bad && g_verify_mismatch.fetch_add(1, std::memory_order_relaxed) < 16) {
				std::fprintf(stderr,
				             "PageManager: deferred protection mismatch at 0x%016" PRIx64
				             " (state %u, host 0x%08lx)\n",
				             address, static_cast<unsigned>(perms), info.Protect);
			}
		}
#else
		(void)region;
		(void)region_base;
		(void)first;
		(void)last;
#endif
	}

	template <bool track, bool is_read>
	void UpdatePageWatchers(uint64_t vaddr, uint64_t size) {
		ValidateRange(vaddr, size);
		const auto begin = Common::AlignDown(vaddr, PAGE_SIZE);
		const auto end   = Common::AlignUp(vaddr + size, PAGE_SIZE);
		for (auto chunk_begin = begin; chunk_begin < end;) {
			const auto chunk_end = std::min(end, Common::AlignUp(chunk_begin + 1, REGION_SIZE));
			const auto region_base = Common::AlignDown(chunk_begin, REGION_SIZE);
			auto*      region = track ? GetOrCreateRegion(chunk_begin) : FindRegion(chunk_begin);
			if (region == nullptr) {
				Fatal("untracking unknown page 0x%016" PRIx64, chunk_begin);
			}
			const auto first = static_cast<size_t>((chunk_begin - region_base) / PAGE_SIZE);
			const auto last  = static_cast<size_t>((chunk_end - region_base) / PAGE_SIZE);
			UpdateRegionWatchers<track, is_read, false>(*region, region_base, first, last);
			chunk_begin = chunk_end;
		}
	}

	std::unique_ptr<std::atomic<Region*>[]> regions;
	std::vector<std::unique_ptr<Region>>    region_storage;
	std::mutex                              region_mutex;
};

static_assert(std::atomic<void*>::is_always_lock_free);

PageManager::PageManager(): m_impl(std::make_unique<Impl>()) {}

PageManager::~PageManager() = default;

uint64_t PageManager::GetPageSize() const {
	return PAGE_SIZE;
}

template <bool track, bool is_read>
void PageManager::UpdatePageWatchers(uint64_t vaddr, uint64_t size) {
	m_impl->UpdatePageWatchers<track, is_read>(vaddr, size);
}

bool PageManager::GuestComputeScopeContracts() noexcept {
 using Mode=Common::VirtualMemory::Mode;
 const auto check=[](Mode cpu,bool gpu_may_write,Mode expected) {
  const auto host=static_cast<Mode>(static_cast<uint32_t>(cpu)|((static_cast<uint32_t>(cpu)&2u)>>1));
  Impl::PageState page;
  if(!page.CanGuestComputeScope()) return false;
  page.SetGuestComputeScope(true,cpu,gpu_may_write);
  if(page.Perms()!=expected) return false;
  page.AddDelta<1,false>(0);
  if(page.CanGuestComputeScope() || page.Perms()!=expected || page.write_watchers!=1 || page.access_watchers) return false;
  page.AddDelta<1,true>(0);
  if(page.Perms()!=Mode::NoAccess || page.access_watchers!=1) return false;
  page.SetGuestComputeScope(false,cpu,gpu_may_write);page.ClearCpuMaskIfUnwatched();
  if(page.guest_compute_scope || page.access_watchers!=1 || page.Perms()!=Mode::NoAccess || !page.cpu_permissions_valid) return false;
  page.AddDelta<-1,true>(0);
  if(page.Perms()!=static_cast<Mode>(static_cast<uint32_t>(host)&1u) || page.write_watchers!=1) return false;
  page.AddDelta<-1,false>(0);
  const auto final=page.Perms();page.ClearCpuMaskIfUnwatched();
  if(final!=host || page.access_watchers || page.write_watchers || page.guest_compute_scope || page.cpu_permissions_valid) return false;
  Impl::PageState unavailable;unavailable.AddDelta<1,true>(0);
  if(unavailable.CanGuestComputeScope() || unavailable.guest_compute_scope) return false;
  unavailable.AddDelta<-1,true>(0);return unavailable.CanGuestComputeScope();
 };
 return check(Mode::Read,true,Mode::NoAccess) && check(Mode::Write,true,Mode::NoAccess) && check(Mode::NoAccess,true,Mode::NoAccess) &&
        check(Mode::Read,false,Mode::Read) && check(Mode::ReadWrite,false,Mode::Read) && check(Mode::Write,false,Mode::Read) &&
        check(Mode::NoAccess,false,Mode::NoAccess);
}
bool PageManager::CanGuestComputeScope(uint64_t address,uint64_t size) const {
 if(!GuestRange{address,size}.Valid() || (address|size)%PAGE_SIZE) return false;
 for(auto at=address;at<address+size;at+=PAGE_SIZE) { auto* region=m_impl->FindRegion(at);if(!region) continue;SpinGuard lock(region->lock);const auto& page=region->pages[(at%REGION_SIZE)/PAGE_SIZE];if(!page.CanGuestComputeScope()) return false; }
 return true;
}
bool PageManager::UnwatchedPage(uint64_t address) const {
 if(address%PAGE_SIZE || !GuestRange{address,PAGE_SIZE}.Valid()) return false;
 auto* region=m_impl->FindRegion(address);
 if(!region) return true;
 SpinGuard lock(region->lock);
 const auto& page=region->pages[(address%REGION_SIZE)/PAGE_SIZE];
 return !page.write_watchers && page.CanGuestComputeScope();
}
bool PageManager::SoleWriteWatcher(uint64_t address) const {
 if(address%PAGE_SIZE || !GuestRange{address,PAGE_SIZE}.Valid()) return false;
 auto* region=m_impl->FindRegion(address);
 if(!region) return false;
 SpinGuard lock(region->lock);
 const auto& page=region->pages[(address%REGION_SIZE)/PAGE_SIZE];
 return page.write_watchers==1 && page.CanGuestComputeScope();
}
void PageManager::SetGuestComputeScope(uint64_t address,uint64_t size,bool enabled,Common::VirtualMemory::Mode cpu,bool gpu_may_write) {
 EXIT_IF((!GuestRange{address,size}.Valid() || (address|size)%PAGE_SIZE));
 using Mode=Common::VirtualMemory::Mode;
 const bool immediate=!(t_deferred.capture && t_deferred.active);
 const auto end=address+size;
 for(auto chunk_begin=address;chunk_begin<end;) {
  const auto region_base=Common::AlignDown(chunk_begin,REGION_SIZE);
  const auto chunk_end=std::min(end,region_base+REGION_SIZE);
  auto& region=*m_impl->GetOrCreateRegion(chunk_begin);
  SpinGuard lock(region.lock);
  const auto first=(chunk_begin-region_base)/PAGE_SIZE;
  const auto last=(chunk_end-region_base)/PAGE_SIZE;
  auto run_begin=first;
  Mode run_mode=Mode::NoAccess;
  const auto protect=[&](uint64_t run_end) {
   if(run_begin==run_end) return;
   m_impl->Protect(region_base+run_begin*PAGE_SIZE,(run_end-run_begin)*PAGE_SIZE,run_mode,enabled ? "scope_enter" : "scope_exit");
   if(!enabled) for(auto index=run_begin;index<run_end;++index) {
    auto& stamp=region.scope_retry[index];
    const auto previous=stamp.load(std::memory_order_relaxed);
    const auto accesses=previous&ScopeCpuAccess(run_mode);
    const bool restored=immediate && (previous&ScopeWaiting) && accesses;
    stamp.store((previous&~ScopeState) | (restored ? ScopeRestored|accesses : 0),std::memory_order_release);
    if(immediate) region.pages[index].ClearCpuMaskIfUnwatched();
   }
  };
  for(auto index=first;index<last;++index) {
   auto& page=region.pages[index];
   page.SetGuestComputeScope(enabled,cpu,gpu_may_write);
   const auto mode=page.Perms();
   if(mode!=run_mode) {
    protect(index);
    run_begin=index;
    run_mode=mode;
   }
   if(enabled) {
    auto& stamp=region.scope_retry[index];
    const auto generation=stamp.load(std::memory_order_relaxed)&~ScopeState;
    const auto cpu_access=ScopeCpuAccess(cpu);
    const bool wait_for_load=gpu_may_write && !page.access_watchers && (cpu_access&ScopeLoad);
    const bool wait_for_store=!page.write_watchers && (mode==Mode::Read || wait_for_load) && (cpu_access&ScopeStore);
    const auto accesses=(wait_for_load ? ScopeLoad : 0) | (wait_for_store ? ScopeStore : 0);
    const auto state=immediate && accesses ? ScopeWaiting|accesses : 0;
    // Publish every page's ticket before blocking access to the run.
    stamp.store(generation+(ScopeState+1)+state,std::memory_order_release);
   }
  }
  protect(last);
  chunk_begin=chunk_end;
 }
}
GuestGpuScopeRetry PageManager::GpuScopeFault(uint64_t address, PageFaultAccess access) const noexcept {
 const auto* region=m_impl->FindRegion(address);
 if(!region) return {};
 const auto stamp=region->scope_retry[(address%REGION_SIZE)/PAGE_SIZE].load(std::memory_order_acquire);
 const auto requested=access==PageFaultAccess::Read ? ScopeLoad : access==PageFaultAccess::Write ? ScopeStore : 0;
 if(!(stamp&requested) || !(stamp&(ScopeWaiting|ScopeRestored))) return {};
 return {stamp&~ScopeState,(stamp&ScopeWaiting)!=0};
}
uint64_t PageManager::RestoreProtection(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode guest,
                                        bool lock_regions) noexcept {
	using Mode       = Common::VirtualMemory::Mode;
	const auto begin = Common::AlignDown(vaddr, PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, PAGE_SIZE);
	uint64_t   restored  = 0;
	uint64_t   run_begin = 0;
	Mode       run_mode  = guest;
	bool       in_run    = false;
	const auto flush     = [&](uint64_t at) {
        if (in_run) {
            restored += (at - run_begin) / PAGE_SIZE;
            Impl::ForEachOutsideStacks(run_begin, at - run_begin, run_mode, [](uint64_t b, uint64_t n, Mode m) {
                if (!Common::VirtualMemory::Protect(Common::GuestMemory::HostAddress(b, n), n, m)) {
                    Fatal("protection restore failed at 0x%016" PRIx64, b);
                }
            });
            in_run = false;
        }
	};
	// Pages without a region or a watcher already hold `guest`: only watched pages are protected.
	for (auto chunk = begin; chunk < end;) {
		const auto chunk_end = std::min(end, Common::AlignDown(chunk, REGION_SIZE) + REGION_SIZE);
		if (auto* region = m_impl->FindRegion(chunk); region != nullptr) {
			std::optional<SpinGuard> lock;
			if (lock_regions) {
				lock.emplace(region->lock);
			}
			for (auto address = chunk; address < chunk_end; address += PAGE_SIZE) {
				auto& page = region->pages[(address % REGION_SIZE) / PAGE_SIZE];
				// A guest protection change replaces the rights remembered for the end of the watch.
				if (lock_regions && page.cpu_permissions_valid) {
					page.SetCpuPermissions(guest);
				}
				const auto mode = page.Perms(guest);
				if (mode == guest) {
					flush(address);
					continue;
				}
				if (in_run && mode == run_mode) {
					continue;
				}
				flush(address);
				run_begin = address;
				run_mode  = mode;
				in_run    = true;
			}
			flush(chunk_end);
		}
		chunk = chunk_end;
	}
	return restored;
}

template void PageManager::UpdatePageWatchers<true, true>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<true, false>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<false, true>(uint64_t, uint64_t);
template void PageManager::UpdatePageWatchers<false, false>(uint64_t, uint64_t);

void PageManager::BeginDeferredProtect() noexcept {
	t_deferred.active = true;
}

PageManager::DeferCapture::DeferCapture(bool written) noexcept
    : m_previous(t_deferred.capture), m_previous_written(t_deferred.written) {
	t_deferred.capture = true;
	t_deferred.written = written;
}

PageManager::DeferCapture::~DeferCapture() {
	t_deferred.capture = m_previous;
	t_deferred.written = m_previous_written;
}

bool PageManager::DeferringProtect() noexcept {
	return t_deferred.active;
}

// Applies the written list or the other one (taken under the span lock) in merged runs.
void PageManager::FlushSpanList(bool written) noexcept {
	auto& list = written ? g_written_spans : g_deferred_spans;
	auto& any  = written ? g_written_any : g_deferred_any;
	if (!any.load(std::memory_order_acquire)) {
		return;
	}
	constexpr uint64_t MaxGap = 16 * PAGE_SIZE;
	auto&              spans  = t_deferred.scratch;
	spans.clear();
	{
		SpinGuard lock(g_deferred_lock);
		std::swap(spans, list);
		any.store(false, std::memory_order_relaxed);
	}
	// ApplyDeferred's protections are made at once.
	t_deferred.applying         = true;
	t_deferred.applying_written = written;
	std::sort(spans.begin(), spans.end(), [](const DeferredSpan& a, const DeferredSpan& b) {
		return a.impl != b.impl ? a.impl < b.impl : a.begin < b.begin;
	});
	for (size_t i = 0; i < spans.size();) {
		auto   merged = spans[i];
		size_t j      = i + 1;
		for (; j < spans.size(); j++) {
			const auto& next = spans[j];
			if (next.impl != merged.impl || next.mode != merged.mode ||
			    next.begin > merged.end + MaxGap) {
				break;
			}
			merged.end = std::max(merged.end, next.end);
		}
		static_cast<Impl*>(merged.impl)->ApplyDeferred(merged.begin, merged.end, merged.mode);
		i = j;
	}
	spans.clear();
	t_deferred.applying         = false;
	t_deferred.applying_written = false;
}

void PageManager::FlushDeferredProtect() noexcept {
	FlushSpanList(true);
	FlushSpanList(false);
}

void PageManager::FlushWrittenProtect() noexcept {
	FlushSpanList(true);
}

bool PageManager::WrittenProtectPending() noexcept {
	return g_written_any.load(std::memory_order_relaxed);
}

PageManager::WrittenDeferStats PageManager::TakeWrittenDeferStats() noexcept {
	return {g_written_recorded.exchange(0, std::memory_order_relaxed),
	        g_written_calls.exchange(0, std::memory_order_relaxed)};
}

void PageManager::SetDeferredVerify(bool on) noexcept {
	g_verify_deferred.store(on, std::memory_order_relaxed);
}

PageManager::DeferredVerifyStats PageManager::GetDeferredVerifyStats() noexcept {
	return {g_verify_checked.load(std::memory_order_relaxed),
	        g_verify_mismatch.load(std::memory_order_relaxed)};
}

void PageManager::EndDeferredProtect() noexcept {
	FlushDeferredProtect();
	t_deferred.active = false;
}

template <bool track, bool is_read>
void PageManager::UpdatePageWatchersForRegion(uint64_t base_addr, RegionBits& mask) {
	const auto start_range = mask.FirstRange();
	const auto end_range   = mask.LastRange();
	const auto first       = start_range.first;
	const auto last        = end_range.second;
	if (start_range.second == end_range.second) {
		m_impl->UpdatePageWatchers<track, is_read>(base_addr + first * PAGE_SIZE,
		                                           (last - first) * PAGE_SIZE);
		return;
	}

	auto* region = track ? m_impl->GetOrCreateRegion(base_addr) : m_impl->FindRegion(base_addr);
	if (region == nullptr) {
		Fatal("untracking unknown region 0x%016" PRIx64, base_addr);
	}
	m_impl->UpdateRegionWatchers<track, is_read, true>(*region, base_addr, first, last, &mask);
}

template void PageManager::UpdatePageWatchersForRegion<true, true>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<true, false>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<false, true>(uint64_t, RegionBits&);
template void PageManager::UpdatePageWatchersForRegion<false, false>(uint64_t, RegionBits&);

} // namespace Libs::Graphics
