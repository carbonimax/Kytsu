#include <stdexcept>
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/memTrackProf.h"

#include "common/alignment.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/cmdRecord.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/unmapWaitPolicy.h"
#include "graphics/host_gpu/renderer/uploadHeadCheck.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "kernel/memory.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <optional>
#include <unordered_map>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics {

static std::atomic<BufferCache*> g_import_cache {nullptr};

// KYTY_EAGER_READBACK=0|1|2 (default 1; 0 turns it off). 1: a page the CPU read back while it was
// GPU-written (requests of at most 16 tracker pages, never forgotten) is downloaded again at the end
// of each command buffer that writes it, in that command buffer, and published once it completed. A
// later read finds the page clean, or waits for that download only. 2: verify: the same downloads and
// publications, but the pages stay GPU-written, so the usual readback downloads them again and
// compares its bytes with the published ones ("PERF eager" diffs, first addresses logged).
// Needs asynchronous fault readbacks and no KYTY_MEM_IMPORT.
namespace EagerReadback {
int Mode() {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_EAGER_READBACK");
		const auto  v     = value != nullptr ? std::strtol(value, nullptr, 10) : 1;
		return v == 1 || v == 2 ? static_cast<int>(v) : 0;
	}();
	return mode;
}
struct Stats {
	std::atomic<uint64_t> bytes {0}, kept {0}, copies {0}, temporaries {0}, waits {0}, verified {0}, diffs {0},
	    lost {0};
};
Stats& S() {
	static Stats stats;
	return stats;
}
// =2: bytes published early whose next download compares with them (any thread).
std::mutex g_verify_mutex;
RangeSet   g_verify;
void Forget(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(g_verify_mutex);
	g_verify.Subtract(vaddr, size);
}
// =2: called with the bytes a readback is about to write to guest memory.
void Verify(uint64_t guest, const uint8_t* host, uint64_t size) {
	std::lock_guard lock(g_verify_mutex);
	if (!g_verify.Intersects(guest, size)) {
		return;
	}
	std::vector<uint8_t> published;
	g_verify.ForEachInRange(guest, size, [&](uint64_t begin, uint64_t end) {
		published.resize(end - begin);
		if (!Libs::LibKernel::Memory::TryReadBacking(begin, published.data(), end - begin)) {
			return;
		}
		S().verified.fetch_add(end - begin, std::memory_order_relaxed);
		if (std::memcmp(published.data(), host + (begin - guest), end - begin) != 0) {
			uint64_t at = 0;
			while (published[at] == host[begin - guest + at]) {
				at++;
			}
			if (S().diffs.fetch_add(1, std::memory_order_relaxed) < 16) {
				std::printf("BufferCache: KYTY_EAGER_READBACK=2 diff at 0x%016" PRIx64 " (range 0x%016" PRIx64
				            "+0x%" PRIx64 ")\n",
				            begin + at, begin, end - begin);
				std::fflush(stdout);
			}
		}
	});
	g_verify.Subtract(guest, size);
}
void Report(double seconds, uint64_t frames) {
	if (Mode() == 0 || seconds <= 0.0) {
		return;
	}
	const double fr  = frames != 0 ? static_cast<double>(frames) : 1.0;
	auto&        st  = S();
	const auto   kib = [&](std::atomic<uint64_t>& v) { return static_cast<double>(v.exchange(0)) / 1024.0 / fr; };
	const auto   per = [&](std::atomic<uint64_t>& v) { return static_cast<double>(v.exchange(0)) / fr; };
	// Per frame, except the totals diffs and lost.
	const auto dl = kib(st.bytes), kept = kib(st.kept), copies = per(st.copies), temps = per(st.temporaries),
	           waits = per(st.waits), verified = kib(st.verified);
	std::printf("PERF eager mode=%d %.1fs dl_kib=%.1f kept_kib=%.1f copies=%.2f temporaries=%.2f writer_waits=%.2f "
	            "verified_kib=%.1f diffs=%" PRIu64 " lost=%" PRIu64 "\n",
	            Mode(), seconds, dl, kept, copies, temps, waits, verified, st.diffs.load(), st.lost.load());
	std::fflush(stdout);
}
} // namespace EagerReadback


// Second queue (KYTY_READBACK_QUEUE) for guest-fault readbacks of GPU writes that already
// completed: the copy does not wait behind the work queued on the main queue. GPU thread:
// Allocate, Begin, Submit. Faulting threads: Wait, Release.
class ReadbackQueue {
public:
	static constexpr uint64_t RingSize = 32ull * 1024 * 1024;

	ReadbackQueue(GraphicContext& graphics, CommandScheduler& scheduler)
	    : m_graphics(graphics),
	      m_ring(graphics, scheduler, MemoryUsage::Download, 0, vk::BufferUsageFlagBits::eTransferDst,
	             RingSize) {
		EXIT_IF(m_ring.Mapped().empty());
		vk::CommandPoolCreateInfo pool {};
		pool.queueFamilyIndex = graphics.readback_family;
		pool.flags            = vk::CommandPoolCreateFlagBits::eTransient |
		             vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		EXIT_IF(graphics.device.createCommandPool(&pool, nullptr, &m_pool) != vk::Result::eSuccess);
		vk::SemaphoreTypeCreateInfo type {};
		type.semaphoreType = vk::SemaphoreType::eTimeline;
		type.initialValue  = 0;
		vk::SemaphoreCreateInfo create {};
		create.pNext = &type;
		EXIT_IF(graphics.device.createSemaphore(&create, nullptr, &m_semaphore) != vk::Result::eSuccess);
	}
	~ReadbackQueue() {
		Wait(m_next - 1);
		m_graphics.device.destroyCommandPool(m_pool, nullptr);
		m_graphics.device.destroySemaphore(m_semaphore, nullptr);
	}
	KYTY_CLASS_NO_COPY(ReadbackQueue);

	[[nodiscard]] vk::Semaphore Semaphore() const noexcept { return m_semaphore; }
	[[nodiscard]] uint64_t      LastTick() const noexcept { return m_next - 1; }
	[[nodiscard]] uint64_t      CompletedTick() {
		uint64_t value = 0;
		RequireVulkanSuccess(m_graphics.device.getSemaphoreCounterValue(m_semaphore, &value),
		                     "readback vkGetSemaphoreCounterValue");
		return value;
	}
	[[nodiscard]] Buffer&       Ring() noexcept { return m_ring; }

	// Ring space for `size` bytes, released by Release(seq) once published.
	[[nodiscard]] bool Allocate(uint64_t size, uint64_t& offset, uint64_t& seq) {
		size = Common::AlignUp(size, 256);
		std::lock_guard lock(m_mutex);
		while (!m_live.empty() && m_live.front().released) {
			m_live.pop_front();
		}
		if (size > RingSize / 2) {
			return false;
		}
		uint64_t at = m_head;
		if (m_live.empty()) {
			if (at + size > RingSize) {
				at = 0;
			}
		} else {
			const auto tail = m_live.front().begin;
			if (at >= tail) {
				if (at + size > RingSize) {
					if (size > tail) {
						return false;
					}
					at = 0;
				}
			} else if (at + size > tail) {
				return false;
			}
		}
		m_head = at + size;
		seq    = ++m_seq;
		m_live.push_back({seq, at, false});
		offset = at;
		return true;
	}
	void Release(uint64_t seq) {
		std::lock_guard lock(m_mutex);
		for (auto& live: m_live) {
			if (live.seq == seq) {
				live.released = true;
				break;
			}
		}
	}

	[[nodiscard]] vk::CommandBuffer Begin() {
		uint64_t completed = 0;
		RequireVulkanSuccess(m_graphics.device.getSemaphoreCounterValue(m_semaphore, &completed),
		                     "readback vkGetSemaphoreCounterValue");
		size_t index = m_commands.size();
		for (size_t i = 0; i < m_commands.size(); i++) {
			if (m_commands[i].second <= completed) {
				index = i;
				break;
			}
		}
		if (index == m_commands.size()) {
			vk::CommandBufferAllocateInfo allocate {};
			allocate.commandPool        = m_pool;
			allocate.level              = vk::CommandBufferLevel::ePrimary;
			allocate.commandBufferCount = 1;
			vk::CommandBuffer command;
			EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, &command) != vk::Result::eSuccess);
			m_commands.emplace_back(command, 0);
		}
		m_current = index;
		auto command = m_commands[index].first;
		command.reset({});
		vk::CommandBufferBeginInfo begin {};
		begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		EXIT_IF(command.begin(&begin) != vk::Result::eSuccess);
		return command;
	}
	// Submits the command buffer of Begin after `main_tick` of the main timeline (complete
	// already: the wait only orders its memory). Returns the readback-queue tick.
	uint64_t Submit(vk::Semaphore main_semaphore, uint64_t main_tick) {
		auto command = m_commands[m_current].first;
		EXIT_IF(command.end() != vk::Result::eSuccess);
		const uint64_t                    tick       = m_next++;
		const vk::PipelineStageFlags      wait_stage = vk::PipelineStageFlagBits::eTransfer;
		vk::TimelineSemaphoreSubmitInfo   timeline {};
		timeline.waitSemaphoreValueCount   = 1;
		timeline.pWaitSemaphoreValues      = &main_tick;
		timeline.signalSemaphoreValueCount = 1;
		timeline.pSignalSemaphoreValues    = &tick;
		vk::SubmitInfo submit {};
		submit.pNext                = &timeline;
		submit.waitSemaphoreCount   = 1;
		submit.pWaitSemaphores      = &main_semaphore;
		submit.pWaitDstStageMask    = &wait_stage;
		submit.commandBufferCount   = 1;
		submit.pCommandBuffers      = &command;
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores    = &m_semaphore;
		vk::Result result;
		if (m_graphics.readback_family == m_graphics.queue_family) {
			// Same family: the driver may serialize queue access across queues.
			Common::LockGuard lock(m_graphics.queue_mutex);
			result = m_graphics.readback_queue.submit(1, &submit, nullptr);
		} else {
			result = m_graphics.readback_queue.submit(1, &submit, nullptr);
		}
		m_graphics.ReportDeviceLost(result, "readback vkQueueSubmit");
		EXIT_IF(result != vk::Result::eSuccess);
		m_commands[m_current].second = tick;
		return tick;
	}
	void Wait(uint64_t tick) {
		EXIT_IF(!WaitFor(tick,UINT64_MAX));
	}
	bool WaitUntil(uint64_t tick,std::chrono::steady_clock::time_point deadline) {
		const auto remaining=std::max(deadline-std::chrono::steady_clock::now(),std::chrono::steady_clock::duration::zero());
		return WaitFor(tick,uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count()));
	}
	bool WaitFor(uint64_t tick,uint64_t timeout) {
		if (tick == 0) return true;
		vk::SemaphoreWaitInfo wait {};
		wait.semaphoreCount = 1;
		wait.pSemaphores    = &m_semaphore;
		wait.pValues        = &tick;
		const auto result = m_graphics.device.waitSemaphores(&wait, timeout);
		if (result == vk::Result::eTimeout) return false;
		m_graphics.ReportDeviceLost(result, "readback vkWaitSemaphores");
		EXIT_IF(result != vk::Result::eSuccess);
		return true;
	}

private:
	struct Live {
		uint64_t seq      = 0;
		uint64_t begin    = 0;
		bool     released = false;
	};

	GraphicContext&                                       m_graphics;
	Buffer                                                m_ring;
	vk::CommandPool                                       m_pool      = nullptr;
	vk::Semaphore                                         m_semaphore = nullptr;
	std::vector<std::pair<vk::CommandBuffer, uint64_t>>   m_commands;
	size_t                                                m_current = 0;
	uint64_t                                              m_next    = 1;
	std::mutex                                            m_mutex;
	std::deque<Live>                                      m_live;
	uint64_t                                              m_head = 0;
	uint64_t                                              m_seq  = 0;
};

namespace {

constexpr uint64_t MiB           = 1024 * 1024;
constexpr uint64_t GdsBufferSize = 64 * 1024;

std::pair<Buffer*, uint64_t> UploadMemory(GraphicContext& graphics, CommandScheduler& scheduler,
                                        StreamBuffer& staging, uint64_t size, uint64_t alignment,
                                        vk::BufferUsageFlags usage, const auto& write) {
	const auto [mapped, offset] = staging.Map(size, alignment);
	if (mapped != nullptr) {
		{
			PerfStats::ScopedTimer timer(PerfStats::Counter::StagingWriteNs,
			                             PerfStats::Counter::StagingWriteCount);
			write(mapped, offset);
		}
		PerfStats::Add(PerfStats::Counter::StagingWriteBytes, size);
		staging.Commit();
		return {&staging, offset};
	}

	// Large transfers use the same one-time host allocation as ordinary buffer uploads.
	auto temporary = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::Upload, 0,
	                                         usage, size);
	write(temporary->Mapped().data(), 0);
	temporary->Flush(0, size);
	auto* buffer = temporary.get();
	scheduler.DeferRelease([owner = std::move(temporary)]() mutable { owner.reset(); });
	return {buffer, 0};
}

} // namespace

// KYTY_MEM_IMPORT counters ("PERF import" lines, KYTY_PERF_STATS=1).
namespace {

struct ImportStats {
	std::atomic<uint64_t> imported {0};     // cache buffers created on imported memory
	std::atomic<uint64_t> device {0};       // ... in device memory: range not one backing run
	std::atomic<uint64_t> failed {0};       // ... in device memory: import or binding refused
	std::atomic<uint64_t> chunks {0};       // 64 MiB backing chunks imported
	std::atomic<uint64_t> own {0};          // large buffers importing their own range
	std::atomic<uint64_t> import_ns {0};    // time in vkAllocateMemory (imports)
	std::atomic<uint64_t> read_syncs {0};   // read synchronizations: nothing to upload
	std::atomic<uint64_t> write_syncs {0};  // write synchronizations: ownership only, no copy
	std::atomic<uint64_t> published {0};    // GPU writes published without a copy, already complete
	std::atomic<uint64_t> waited {0};       // ... after the GPU thread waited for the writer
	std::atomic<uint64_t> wait_ns {0};
	std::atomic<uint64_t> replayed {0};     // guest faults that waited for the writer themselves
	std::atomic<uint64_t> stream_skips {0}; // small reads bound directly instead of stream copies
	std::atomic<uint64_t> join_copies {0};  // GPU-written ranges copied into a new imported buffer
	std::atomic<uint64_t> dropped {0};      // imported buffers deleted at unmap
	std::atomic<uint64_t> image_syncs {0};  // texel buffers filled from an image (guest memory written)
	std::atomic<uint64_t> owned_labels {0}; // GPU-owned labels written in the stream only
	std::atomic<uint64_t> cp_writes {0};    // command-processor CPU writes into imported memory
	std::atomic<uint64_t> cp_waits {0};     // ... that waited for earlier GPU work
	std::atomic<uint64_t> cp_wait_ns {0};
	std::atomic<uint64_t> write_demotes {0}; // imported buffers sent back to device memory by a GPU write
};

ImportStats g_import_stats;

// KYTY_MEM_IMPORT_LOG=1 (diagnostic): log every imported buffer and the GPU-written ranges of each.
static bool ImportLogEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_MEM_IMPORT_LOG");
		return value != nullptr && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// First GPU write of each 16 KiB page of imported memory (KYTY_MEM_IMPORT_LOG, GPU thread).
std::unordered_set<uint64_t> g_import_logged_writes;

uint64_t ImportNowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

} // namespace

// Imports the writable backing alias of guest direct memory (never protected, so always importable)
// in 64 MiB chunks every 32 MiB: a range of up to 32 MiB always fits in one chunk. Chunks stay
// imported until shutdown. Larger buffers import their own range.
class BufferCache::HostImport {
public:
	static constexpr uint64_t ChunkStride = 32ull * 1024 * 1024;
	static constexpr uint64_t ChunkSize   = 2 * ChunkStride;
	static constexpr uint64_t ImportSlack = 64ull * 1024; // > one caching page (16 KiB)

	explicit HostImport(GraphicContext& graphics, bool coherent_only = false)
	    : m_graphics(graphics), m_base(LibKernel::Memory::BackingAliasBase()),
	      m_size(LibKernel::Memory::BackingAliasSize()), m_coherent_only(coherent_only) {}
	~HostImport() {
		for (auto& [index, memory]: m_chunks) {
			(void)index;
			if (memory != nullptr) {
				m_graphics.device.freeMemory(memory);
			}
		}
	}
	KYTY_CLASS_NO_COPY(HostImport);

	[[nodiscard]] bool Valid() const noexcept { return m_base != 0 && m_size != 0; }

	// Memory for a buffer of `size` bytes whose guest bytes start at host address `host` (inside the
	// alias); nullopt when it cannot be imported.
	std::optional<ImportedMemory> Acquire(uint64_t host, uint64_t size, vk::BufferUsageFlags flags) {
		if (host < m_base || size == 0 || host - m_base > m_size || size > m_size - (host - m_base)) {
			return std::nullopt;
		}
		const auto requirements = Buffer::ImportedRequirements(m_graphics, flags, size);
		const auto offset       = host - m_base;
		std::lock_guard lock(m_mutex);
		if (m_type == UINT32_MAX) {
			m_type = PickType(requirements.memoryTypeBits);
		}
		if (m_type == UINT32_MAX || (requirements.memoryTypeBits & (1u << m_type)) == 0) {
			return std::nullopt;
		}
		// BDA shaders address whole caching pages from a buffer's device address: keep the imported
		// memory mapped past the buffer's end, or a read of its last page leaves the allocation.
		const auto needed      = requirements.size + ImportSlack;
		const auto index       = offset / ChunkStride;
		const auto chunk_begin = index * ChunkStride;
		const auto chunk_size  = std::min(ChunkSize, m_size - chunk_begin);
		const auto in_chunk    = offset - chunk_begin;
		const auto alignment = std::max<uint64_t>(m_graphics.host_import_alignment, 1);
		if (needed <= chunk_size && in_chunk <= chunk_size - needed && (m_base + chunk_begin) % alignment == 0 &&
		    in_chunk % std::max<uint64_t>(requirements.alignment, 1) == 0) {
			auto [it, inserted] = m_chunks.try_emplace(index, nullptr);
			if (inserted) {
				it->second = Import(m_base + chunk_begin, chunk_size);
				if (it->second != nullptr) {
					g_import_stats.chunks.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (it->second == nullptr) {
				return std::nullopt;
			}
			return ImportedMemory {it->second, in_chunk, false};
		}
		// Larger than a chunk stride (or past the last chunk): import exactly this range.
		const auto bytes     = Common::AlignUp(needed, alignment);
		if (host % alignment != 0 || bytes > m_size - offset) {
			return std::nullopt;
		}
		auto memory = Import(host, bytes);
		if (memory == nullptr) {
			return std::nullopt;
		}
		g_import_stats.own.fetch_add(1, std::memory_order_relaxed);
		return ImportedMemory {memory, 0, true};
	}

private:
	[[nodiscard]] uint32_t PickType(uint32_t buffer_bits) {
		vk::MemoryHostPointerPropertiesEXT properties {};
		const auto result = m_graphics.device.getMemoryHostPointerPropertiesEXT(
		    vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
		    reinterpret_cast<const void*>(m_base), &properties);
		if (result != vk::Result::eSuccess) {
			return UINT32_MAX;
		}
		const auto  bits  = properties.memoryTypeBits & buffer_bits;
		const auto& types = m_graphics.physical_device_memory_properties;
		uint32_t    any   = UINT32_MAX;
		for (uint32_t i = 0; i < types.memoryTypeCount; i++) {
			if ((bits & (1u << i)) == 0) {
				continue;
			}
			if (types.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eHostCoherent) {
				return i;
			}
			any = std::min(any, i);
		}
		return m_coherent_only ? UINT32_MAX : any;
	}

	[[nodiscard]] vk::DeviceMemory Import(uint64_t host, uint64_t size) {
		vk::ImportMemoryHostPointerInfoEXT import {};
		import.handleType   = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT;
		import.pHostPointer = reinterpret_cast<void*>(host);
		vk::MemoryAllocateFlagsInfo flags {};
		flags.pNext = &import;
		flags.flags = vk::MemoryAllocateFlagBits::eDeviceAddress;
		vk::MemoryAllocateInfo allocate {};
		allocate.pNext           = &flags;
		allocate.allocationSize  = size;
		allocate.memoryTypeIndex = m_type;
		vk::DeviceMemory memory  = nullptr;
		const auto       start   = ImportNowNs();
		const auto       result  = m_graphics.device.allocateMemory(&allocate, nullptr, &memory);
		g_import_stats.import_ns.fetch_add(ImportNowNs() - start, std::memory_order_relaxed);
		if (result != vk::Result::eSuccess) {
			LOGF("BufferCache: host memory import refused (%d) host=0x%016" PRIx64 " size=0x%" PRIx64 "\n",
			     static_cast<int>(result), host, size);
			return nullptr;
		}
		return memory;
	}

	GraphicContext&                                m_graphics;
	uint64_t                                       m_base = 0;
	uint64_t                                       m_size = 0;
	uint32_t                                       m_type = UINT32_MAX;
	bool                                           m_coherent_only;
	std::mutex                                     m_mutex;
	std::unordered_map<uint64_t, vk::DeviceMemory> m_chunks;
};

void BufferCache::ReportImport(double seconds) {
	if (seconds <= 0.0) {
		return;
	}
	auto&      st           = g_import_stats;
	const auto take         = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
	const auto imported     = take(st.imported);
	const auto device       = take(st.device);
	const auto failed       = take(st.failed);
	const auto chunks       = take(st.chunks);
	const auto own          = take(st.own);
	const auto import_ns    = take(st.import_ns);
	const auto read_syncs   = take(st.read_syncs);
	const auto write_syncs  = take(st.write_syncs);
	const auto published    = take(st.published);
	const auto waited       = take(st.waited);
	const auto wait_ns      = take(st.wait_ns);
	const auto replayed     = take(st.replayed);
	const auto stream_skips = take(st.stream_skips);
	const auto join_copies  = take(st.join_copies);
	const auto dropped      = take(st.dropped);
	const auto image_syncs  = take(st.image_syncs);
	const auto owned_labels = take(st.owned_labels);
	const auto cp_writes    = take(st.cp_writes);
	const auto cp_waits     = take(st.cp_waits);
	const auto cp_wait_ns   = take(st.cp_wait_ns);
	const auto demotes      = take(st.write_demotes);
	if (imported + device + failed + read_syncs + write_syncs + published + waited == 0) {
		return;
	}
	std::printf("PERF import %.1fs: buffers imported=%" PRIu64 " device=%" PRIu64 " failed=%" PRIu64
	            " chunks=%" PRIu64 " own=%" PRIu64 " import=%.1fms | syncs read=%.0f/s write=%.0f/s"
	            " stream_skips=%.0f/s | publish now=%.0f/s waited=%.0f/s(%.2fms/s) replayed=%.0f/s"
	            " | join_copies=%" PRIu64 " dropped=%" PRIu64 " image_syncs=%.0f/s owned_labels=%.0f/s"
	            " | cp_writes=%.0f/s cp_waits=%.0f/s(%.2fms/s) write_demotes=%" PRIu64 "\n",
	            seconds, imported, device, failed, chunks, own, static_cast<double>(import_ns) / 1e6,
	            static_cast<double>(read_syncs) / seconds, static_cast<double>(write_syncs) / seconds,
	            static_cast<double>(stream_skips) / seconds, static_cast<double>(published) / seconds,
	            static_cast<double>(waited) / seconds, static_cast<double>(wait_ns) / 1e6 / seconds,
	            static_cast<double>(replayed) / seconds, join_copies, dropped,
	            static_cast<double>(image_syncs) / seconds, static_cast<double>(owned_labels) / seconds,
	            static_cast<double>(cp_writes) / seconds, static_cast<double>(cp_waits) / seconds,
	            static_cast<double>(cp_wait_ns) / 1e6 / seconds, demotes);
}

void BufferCache::BeforeCpuWrite(uint64_t vaddr, uint64_t size) {
	RecorderHostCopy::NoteCpWrite(vaddr, size);
	if (!m_import || size == 0 || !GuestRange {vaddr, size}.Valid()) {
		return;
	}
	uint64_t latest = 0;
	bool     any    = false;
	for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
		if (!decltype(m_read_ticks)::IsValidPage(chunk)) {
			return;
		}
		if (const auto* tick = m_read_ticks.Find(chunk); tick != nullptr && *tick != 0) {
			latest = std::max(latest, *tick);
			any    = true;
		}
		if (const auto* tick = m_write_ticks.Find(chunk); tick != nullptr) {
			latest = std::max(latest, *tick);
		}
	}
	if (!any) {
		return; // never bound from imported memory
	}
	g_import_stats.cp_writes.fetch_add(1, std::memory_order_relaxed);
	if (latest == 0 || m_scheduler.IsFree(latest)) {
		return;
	}
	const auto start = ImportNowNs();
	if (latest >= m_scheduler.CurrentTick()) {
		latest = m_scheduler.CurrentTick();
		m_scheduler.Flush();
	}
	m_scheduler.Wait(latest);
	g_import_stats.cp_wait_ns.fetch_add(ImportNowNs() - start, std::memory_order_relaxed);
	g_import_stats.cp_waits.fetch_add(1, std::memory_order_relaxed);
}

bool BufferCache::IsImportedRange(uint64_t vaddr, uint64_t size) {
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner == nullptr || !*owner) {
		return false;
	}
	const auto& buffer = m_slot_buffers[*owner];
	return buffer.IsImported() && buffer.IsInBounds(vaddr, size);
}

bool BufferCache::PublishImported(uint64_t vaddr, uint64_t size, bool may_wait, uint64_t* wait_tick) {
	auto tick = LatestWriteTick(vaddr, size);
	if (tick == UINT64_MAX) {
		// Written by the command buffer being recorded: submit it first.
		tick = m_scheduler.CurrentTick();
		m_scheduler.Flush();
	}
	if (tick != 0 && !m_scheduler.IsFree(tick)) {
		if (!may_wait) {
			*wait_tick = tick;
			return false;
		}
		const auto start = ImportNowNs();
		m_scheduler.Wait(tick);
		g_import_stats.wait_ns.fetch_add(ImportNowNs() - start, std::memory_order_relaxed);
		g_import_stats.waited.fetch_add(1, std::memory_order_relaxed);
	} else {
		g_import_stats.published.fetch_add(1, std::memory_order_relaxed);
	}
	m_memory_tracker.ForEachDownloadRange<false>(
	    vaddr, size, [&](uint64_t address, uint64_t bytes) noexcept {
		    {
			    std::lock_guard ranges_lock(m_gpu_ranges_mutex);
			    m_gpu_modified_ranges.Subtract(address, bytes);
		    }
		    ForgetColorMetadataChecks(address, bytes, false);
	    });
	m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, size);
	return true;
}

void BufferCache::DropImported(uint64_t vaddr, uint64_t size) {
	if (!m_import) {
		return;
	}
	std::vector<BufferId> drop;
	auto                  it = m_buffers.upper_bound(vaddr);
	if (it != m_buffers.begin()) {
		--it;
	}
	for (; it != m_buffers.end() && it->first < vaddr + size; ++it) {
		const auto& buffer = m_slot_buffers[it->second];
		if (buffer.IsImported() && buffer.CpuAddress() + buffer.Size() > vaddr) {
			drop.push_back(it->second);
		}
	}
	for (const auto id: drop) {
		auto& buffer = m_slot_buffers[id];
		WaitPendingPublishes(buffer.CpuAddress(), buffer.Size());
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			(void)PublishImported(buffer.CpuAddress(), buffer.Size(), true, nullptr);
		}
		// As the garbage collector: no buffer holds these bytes any more, the next one uploads them.
		m_memory_tracker.MarkRegionAsCpuModifiedExceptGpu(buffer.CpuAddress(), buffer.Size());
		DeleteBuffer(id);
		g_import_stats.dropped.fetch_add(1, std::memory_order_relaxed);
	}
}

void BufferCache::WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source,
                                  uint64_t size) {
	auto* bytes = static_cast<const uint8_t*>(source);
	while (size != 0) {
		const auto chunk  = std::min(size, m_staging_buffer.Size());
		// Copy waits for ring reuse and flushes the fresh host data before submission.
		const auto offset = m_staging_buffer.Copy(bytes, chunk, 4);
		const auto destination_offset = buffer.Offset(address);
		EXIT_IF(destination_offset > buffer.Size() || chunk > buffer.Size() - destination_offset);
		m_scheduler.EndRendering();
		const auto command = m_scheduler.Current().Handle();
		vk::BufferMemoryBarrier2 before {};
		before.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		before.srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		before.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		before.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer        = buffer.Handle();
		before.offset        = destination_offset;
		before.size          = chunk;
		vk::DependencyInfo dependency {};
		dependency.dependencyFlags          = vk::DependencyFlagBits::eByRegion;
		dependency.bufferMemoryBarrierCount = 1;
		dependency.pBufferMemoryBarriers    = &before;
		command.pipelineBarrier2(dependency);
		const vk::BufferCopy copy {offset, destination_offset, chunk};
		command.copyBuffer(m_staging_buffer.Handle(), buffer.Handle(), 1, &copy);
		auto after          = before;
		after.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		after.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
		after.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		after.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		dependency.pBufferMemoryBarriers = &after;
		command.pipelineBarrier2(dependency);
		bytes += chunk;
		address += chunk;
		size -= chunk;
	}
}

void BufferCache::Register(BufferId id) {
	ChangeRegister<true>(id);
}

void BufferCache::Unregister(BufferId id) {
	ChangeRegister<false>(id);
}

template <bool insert>
void BufferCache::ChangeRegister(BufferId id) {
	auto& buffer = m_slot_buffers[id];
	PageTable::PageRange pages {};
	EXIT_IF(!(GuestRange {buffer.CpuAddress(), buffer.Size()}.Valid()) ||
	        !PageTable::TryGetPageRange(buffer.CpuAddress(), buffer.Size(), pages));
	for (size_t page = pages.first; page < pages.last_exclusive; ++page) {
		if constexpr (insert) {
			m_page_table[page] = id;
		} else {
			m_page_table[page] = {};
		}
	}
	const auto size_pages = pages.last_exclusive - pages.first;
	const auto table_offset = PageIndex(buffer.CpuAddress()) * sizeof(vk::DeviceAddress);
	// Under the biased DMA probe no page holds a GPU_READ lease for DMA: the table stays empty.
	const bool writes_guest_addresses = Common::GuestMemory::base == 0 || !GuestDmaProbe();
	m_buffer_set_epoch++;
	if constexpr (insert) {
		m_buffers.emplace(buffer.CpuAddress(), id);
		m_total_used_memory += buffer.Size();
		buffer.lru_id = m_lru_cache.Insert(id, m_gc_tick);
		if (writes_guest_addresses) {
			std::vector<vk::DeviceAddress> addresses;
			addresses.reserve(size_pages);
			for (uint64_t i = 0; i < size_pages; ++i) {
				addresses.push_back(buffer.BufferDeviceAddress() + (i << CACHING_PAGEBITS));
			}
			WriteDataBuffer(m_bda_pagetable_buffer, table_offset,
			                addresses.data(), addresses.size() * sizeof(vk::DeviceAddress));
		}
		QueueBdaSync(buffer.CpuAddress(), buffer.Size());
	} else {
		m_buffers.erase(m_buffers.find(buffer.CpuAddress()));
		m_total_used_memory -= buffer.Size();
		m_lru_cache.Free(buffer.lru_id);
		if (writes_guest_addresses) {
			m_bda_pagetable_buffer.Fill(table_offset, size_pages * sizeof(vk::DeviceAddress), 0);
		} else {
			// Keep the command-buffer lifetime check even without a table update.
			(void)m_scheduler.Current();
		}
		buffer.is_deleted = true;
	}
}

void BufferCache::TouchBuffer(const Buffer& buffer) {
	m_lru_cache.Touch(buffer.lru_id, m_gc_tick);
}

void BufferCache::DeleteBuffer(BufferId id, bool retired) {
	// Only the biased probe leaves the BDA table untouched during Unregister().
	const bool release_now = retired && Common::GuestMemory::base && GuestDmaProbe() &&
	                         !m_readback_queue && !m_slot_buffers[id].IsImported();
	Unregister(id);
	if (release_now) {
		m_slot_buffers.erase(id);
		return;
	}
	// Readback-queue copies may still read the buffer.
	const auto side_tick = m_readback_queue != nullptr ? m_readback_queue->LastTick() : 0;
	if (m_scheduler.Active()) {
		m_scheduler.DeferRelease([this, id, side_tick] {
			if (side_tick != 0) {
				m_readback_queue->Wait(side_tick);
			}
			if (m_graphics.device_address_destruction_waits_for_queue) {
				// Every submitted command buffer may reference this address until Metal completes.
				// ponytail: drains the queue per deletion batch; a per-buffer retire tick would
				// need the driver to stop referencing buffers the work does not use.
				m_scheduler.WaitRetired(m_scheduler.CurrentTick() - 1);
			}
			m_slot_buffers.erase(id);
		});
	} else {
		if (side_tick != 0) {
			m_readback_queue->Wait(side_tick);
		}
		m_slot_buffers.erase(id);
	}
}

std::shared_ptr<BufferCache::ReadbackCompletion> BufferCache::FindPendingPublish(uint64_t vaddr,
                                                                                uint64_t size) {
	{
		std::lock_guard lock(m_pending_mutex);
		for (const auto& pending: m_pending_publishes) {
			if (pending.begin < vaddr + size && vaddr < pending.end) {
				return pending.done;
			}
		}
	}
	return m_eager ? FindEagerPublish(vaddr, size) : nullptr;
}

std::shared_ptr<BufferCache::ReadbackCompletion> BufferCache::FindEagerPublish(uint64_t vaddr, uint64_t size,
                                                                              bool bytes) {
	std::lock_guard lock(m_eager_mutex);
	for (const auto& entry: m_eager_publishes) {
		if ((bytes ? entry->bytes : entry->ranges).Intersects(vaddr, size)) {
			return entry->done;
		}
	}
	return nullptr;
}

// GPU thread (or the CP pipeline's back thread): a readback of GPU-written pages.
void BufferCache::EagerNoteRead(uint64_t vaddr, uint64_t size) {
	if (!m_eager || size == 0 || !m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return;
	}
	const auto first = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto bytes = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE) - first;
	if (bytes <= 16 * TRACKER_PAGE_SIZE) {
		std::lock_guard lock(m_eager_mutex);
		m_eager_pages.Add(first, bytes);
	}
}

// A write binding, before it marks its pages GPU-modified. An eager download in flight over them
// keeps them GPU-modified (its bytes are older); one being published is waited for, as it may be
// clearing that mark. The read-back pages it writes are downloaded at the end of the command buffer.
void BufferCache::EagerNoteWrite(uint64_t vaddr, uint64_t size) {
	if (!m_eager || size == 0) {
		return;
	}
	const auto first = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto bytes = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE) - first;
	const auto work  = PerfStats::t_work_recorded.load(std::memory_order_relaxed);
	std::vector<std::shared_ptr<ReadbackCompletion>> wait;
	{
		std::lock_guard lock(m_eager_mutex);
		for (const auto& entry: m_eager_publishes) {
			if (entry->ranges.Intersects(first, bytes)) {
				if (entry->publishing) {
					wait.push_back(entry->done);
				} else {
					entry->keep.Add(first, bytes);
				}
			}
		}
		EagerNote(m_eager_writes, m_eager_pages, first, first + bytes, work);
	}
	for (const auto& done: wait) {
		EagerReadback::S().waits.fetch_add(1, std::memory_order_relaxed);
		done->Wait();
	}
	if (EagerReadback::Mode() == 2) {
		EagerReadback::Forget(first, bytes);
	}
}

// Pre-submit (GPU thread, the CP pipeline drained): downloads the read-back pages written by this
// command buffer, one copy per buffer inside one pair of barriers. A write binding counts only once a
// draw or dispatch started after it (PerfStats::NoteWork): a submission while a draw is prepared (a
// stream-buffer wrap, a synchronous readback) comes before that draw's writes are recorded.
void BufferCache::EagerRecord() {
	if (m_sync_download != 0) {
		// A synchronous download is submitting: its bytes left the dirty set, unpublished. Next submission.
		return;
	}
	const auto work = PerfStats::t_work_recorded.load(std::memory_order_relaxed);
	RangeSet   in_flight;
	{
		std::lock_guard lock(m_pending_mutex);
		for (const auto& pending: m_pending_publishes) {
			const auto first = Common::AlignDown(pending.begin, TRACKER_PAGE_SIZE);
			in_flight.Add(first, Common::AlignUp(pending.end, TRACKER_PAGE_SIZE) - first);
		}
	}
	RangeSet ready;
	{
		std::lock_guard lock(m_eager_mutex);
		ready = EagerReadyPages(m_eager_writes, m_eager_pages, work, in_flight);
	}
	if (ready.Empty()) {
		return;
	}
	std::vector<BufferId> ids;
	ready.ForEach([&](uint64_t begin, uint64_t end) {
		auto it = m_buffers.upper_bound(begin);
		if (it != m_buffers.begin()) {
			--it;
		}
		for (; it != m_buffers.end() && it->first < end; ++it) {
			const auto& buffer = m_slot_buffers[it->second];
			if (!buffer.IsImported() && buffer.CpuAddress() + buffer.Size() > begin &&
			    std::find(ids.begin(), ids.end(), it->second) == ids.end()) {
				ids.push_back(it->second);
			}
		}
	});
	bool copied = false;
	for (const auto id: ids) {
		auto&                       buffer = m_slot_buffers[id];
		auto                        entry  = std::make_shared<EagerPublish>();
		std::vector<vk::BufferCopy> copies;
		uint64_t                    total_size = 0;
		ready.ForEachInRange(buffer.CpuAddress(), buffer.Size(), [&](uint64_t begin, uint64_t end) {
			const auto before = copies.size();
			CollectDownload(buffer, begin, end - begin, copies, total_size);
			// Only the pages these copies cover get published (and their mark cleared).
			for (auto i = before; i < copies.size(); i++) {
				const auto first = Common::AlignDown(buffer.CpuAddress() + copies[i].srcOffset, TRACKER_PAGE_SIZE);
				entry->ranges.Add(first, Common::AlignUp(buffer.CpuAddress() + copies[i].srcOffset + copies[i].size,
				                                         TRACKER_PAGE_SIZE) - first);
			}
		});
		if (copies.empty()) {
			continue;
		}
		for (const auto& copy: copies) {
			entry->bytes.Add(buffer.CpuAddress() + copy.srcOffset, copy.size);
			if (EagerReadback::Mode() == 2) {
				entry->spans.emplace_back(buffer.CpuAddress() + copy.srcOffset, copy.size);
			}
		}
		EagerReadback::S().bytes.fetch_add(total_size, std::memory_order_relaxed);
		EagerReadback::S().copies.fetch_add(1, std::memory_order_relaxed);
		if (!copied) {
			DownloadBarrier(true);
			copied = true;
		}
		Common::UniqueFunction<void> publish;
		// No wait: a stream-buffer wait for this command buffer would submit it again.
		RecordCollected(buffer, std::move(copies), total_size, publish, false, false);
		entry->done = std::make_shared<ReadbackCompletion>();
		{
			std::lock_guard lock(m_eager_mutex);
			m_eager_publishes.push_back(entry);
		}
		const auto first = Common::AlignDown(buffer.CpuAddress(), TRACKER_PAGE_SIZE);
		const auto last  = Common::AlignUp(buffer.CpuAddress() + buffer.Size(), TRACKER_PAGE_SIZE);
		m_scheduler.DeferPriorityOperation([this, entry, publish = std::move(publish)]() mutable {
			EagerPublishRun(*entry, publish);
		}, first, last);
	}
	if (copied) {
		DownloadBarrier(false);
	}
}

// Priority-operation thread, once the command buffer completed.
void BufferCache::EagerPublishRun(EagerPublish& entry, Common::UniqueFunction<void>& publish) {
	RangeSet keep;
	{
		std::lock_guard lock(m_eager_mutex);
		entry.publishing = true;
		keep             = entry.keep;
	}
	publish();
	RangeSet clean = entry.ranges;
	keep.ForEach([&](uint64_t begin, uint64_t end) {
		clean.Subtract(begin, end - begin);
		entry.ranges.ForEachInRange(begin, end - begin, [](uint64_t b, uint64_t e) {
			EagerReadback::S().kept.fetch_add(e - b, std::memory_order_relaxed);
		});
	});
	if (EagerReadback::Mode() == 1) {
		clean.ForEach(
		    [&](uint64_t begin, uint64_t end) { m_memory_tracker.UnmarkRegionAsGpuModified(begin, end - begin); });
	} else {
		// Verify: the pages stay GPU-written and the bytes dirty, so the next readback downloads them again.
		{
			std::lock_guard ranges_lock(m_gpu_ranges_mutex);
			for (const auto& [begin, bytes]: entry.spans) {
				clean.ForEachInRange(begin, bytes,
				                     [&](uint64_t b, uint64_t e) { m_gpu_modified_ranges.Add(b, e - b); });
			}
		}
		std::lock_guard lock(EagerReadback::g_verify_mutex);
		for (const auto& [begin, bytes]: entry.spans) {
			clean.ForEachInRange(begin, bytes, [&](uint64_t b, uint64_t e) { EagerReadback::g_verify.Add(b, e - b); });
		}
	}
	// Pages bound for writing since the copy keep their mark.
	keep.ForEach([&](uint64_t begin, uint64_t end) {
		if (entry.ranges.Intersects(begin, end - begin) &&
		    !m_memory_tracker.IsRegionGpuModified(begin, end - begin)) {
			EagerReadback::S().lost.fetch_add(1, std::memory_order_relaxed);
		}
	});
	{
		std::lock_guard lock(m_eager_mutex);
		std::erase_if(m_eager_publishes,
		              [&](const std::shared_ptr<EagerPublish>& e) { return e.get() == &entry; });
	}
	entry.done->Signal();
}

void BufferCache::WaitPendingPublishes(uint64_t vaddr, uint64_t size, bool eager) {
	// Readbacks are only left pending in asynchronous mode.
	if (!AsyncFaultReadbacks()) {
		return;
	}
	uint64_t tick = 0;
	std::vector<std::shared_ptr<ReadbackCompletion>> side;
	{
		std::lock_guard lock(m_pending_mutex);
		for (const auto& pending: m_pending_publishes) {
			if (pending.begin < vaddr + size && vaddr < pending.end) {
				if (pending.side) {
					side.push_back(pending.done);
				} else {
					tick = std::max(tick, pending.tick);
				}
			}
		}
	}
	if (m_eager && eager) [[unlikely]] {
		std::lock_guard lock(m_eager_mutex);
		for (const auto& entry: m_eager_publishes) {
			if (entry->ranges.Intersects(vaddr, size)) {
				side.push_back(entry->done); // published by the priority-operation thread
			}
		}
	}
	if (tick != 0) {
		m_scheduler.WaitPriorityOperations(tick);
	}
	// Readback-queue publications are run by the faulting thread, which only waits on that
	// queue's copy.
	for (const auto& done: side) {
		done->Wait();
	}
}

// Only the GPU thread queues main-queue publications (SendCommandSync commands run after
// CpPipeline::Drain), so on that thread a 0 stays 0 until it queues one itself. Side publications
// are left out: the faulting thread runs them without the texture cache lock.
uint64_t BufferCache::WritePublishTick(uint64_t vaddr, uint64_t size) {
	uint64_t        tick = 0;
	std::lock_guard lock(m_pending_mutex);
	for (const auto& pending: m_pending_publishes) {
		// A write to an imported buffer can demote it, which waits over the buffer's whole range.
		if (!pending.side && (m_import || (pending.begin < vaddr + size && vaddr < pending.end))) {
			tick = std::max(tick, pending.tick);
		}
	}
	return tick;
}

void BufferCache::NoteBufferWrite(uint64_t vaddr, uint64_t size, bool cpu_upload) {
	// Also writes recorded outside ObtainBuffer (buffer joins, command-processor writes).
	NoteUse(vaddr, size);
	if ((m_readback_queue == nullptr && !m_import) || size == 0) {
		return;
	}
	if (m_readback_queue != nullptr && !m_side_copies.empty()) {
		// A write recorded now runs after an earlier readback-queue copy of the same bytes only
		// if the main queue waits for it (write after read across queues).
		uint64_t wait = 0;
		for (const auto& copy: m_side_copies) {
			if (copy.begin < vaddr + size && vaddr < copy.end && copy.tick > m_side_completed) {
				wait = std::max(wait, copy.tick);
			}
		}
		if (wait != 0 || m_side_copies.size() > 256) {
			m_side_completed = m_readback_queue->CompletedTick();
			std::erase_if(m_side_copies,
			              [this](const SideCopy& copy) { return copy.tick <= m_side_completed; });
		}
		if (wait > m_side_completed) {
			m_scheduler.WaitBeforeNextSubmit(m_readback_queue->Semaphore(), wait);
		}
	}
	// The ticks only decide whether a readback-queue copy, which copies the GPU-modified bytes of
	// GPU-dirty pages, may run without waiting for the main queue. CPU-data uploads only write
	// CPU-dirty pages, which are never GPU-dirty at the same time, so no such copy reads what they
	// write; a later write binding over those bytes notes its own tick.
	if (cpu_upload) {
		return;
	}
	const auto tick = m_scheduler.CurrentTick();
	for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
		if (decltype(m_write_ticks)::IsValidPage(chunk)) {
			m_write_ticks[chunk] = tick;
		}
	}
}

uint64_t BufferCache::MainQueueBacklog() {
	auto& master = m_scheduler.GetMasterSemaphore();
	master.Refresh();
	const auto known   = master.KnownGpuTick();
	const auto current = m_scheduler.CurrentTick();
	return current - 1 > known ? current - 1 - known : 0;
}

uint64_t BufferCache::LatestWriteTick(uint64_t vaddr, uint64_t size) {
	uint64_t latest = 0;
	for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
		if (!decltype(m_write_ticks)::IsValidPage(chunk)) {
			return UINT64_MAX;
		}
		if (const auto* tick = m_write_ticks.Find(chunk); tick != nullptr) {
			latest = std::max(latest, *tick);
		}
	}
	return latest >= m_scheduler.CurrentTick() ? UINT64_MAX : latest;
}

void BufferCache::NoteUse(uint64_t vaddr, uint64_t size) {
	if (UnmapWait::Mode() == 0 || size == 0) {
		return;
	}
	// shortcut: the tick is the one being recorded at binding time; a submission between the binding and
	// the command that uses it (a stream-ring wrap) moves the command one tick later. Reads of a cached
	// buffer cannot see an unmap (the buffer outlives it, later uploads are queued behind), writes make
	// the range GPU-modified, which keeps the full finish; exact ticks would need a note per recorded command.
	// Memoised binds (descriptors.cpp, kept binding) and stream-ring reads skip this note: they keep an
	// older tick, which is safe for the same reason (reads of a buffer copy or of the ring).
	// Rule for new code: any deferred guest write at command retirement must mark GpuModified or post a
	// ranged priority operation, else the scoped unmap wait does not see it.
	const auto tick  = m_scheduler.CurrentTick();
	const auto first = vaddr >> 16;
	const auto last  = (vaddr + size - 1) >> 16;
	if (tick == m_use_tick && first >= m_use_first && last <= m_use_last) {
		return;
	}
	m_use_first = first;
	m_use_last  = last;
	m_use_tick  = tick;
	for (auto chunk = first; chunk <= last; chunk++) {
		if (decltype(m_use_ticks)::IsValidPage(chunk)) {
			m_use_ticks[chunk] = tick;
		}
	}
}

uint64_t BufferCache::LatestUseTick(uint64_t vaddr, uint64_t size) {
	uint64_t latest = 0;
	for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
		if (!decltype(m_use_ticks)::IsValidPage(chunk)) {
			return UINT64_MAX;
		}
		if (const auto* tick = m_use_ticks.Find(chunk); tick != nullptr) {
			latest = std::max(latest, *tick);
		}
	}
	return latest;
}

bool BufferCache::UnmapNeedsFinish(uint64_t vaddr, uint64_t size) {
	return m_import || m_memory_tracker.IsRegionGpuModified(vaddr, size) ||
	       FindPendingPublish(vaddr, size) != nullptr;
}

// KYTY_SYNC_SIDE_READS=N (default 2): a synchronous read of GPU-written bytes by the GPU thread
// (backing reads of the SRT walker, shader and vertex-table reads: ReadMemoryWindow; fault windows
// published on the GPU thread, e.g. indirect arguments read by the command processor) whose writers
// were all submitted copies them on the readback queue, as guest fault readbacks do, instead of
// recording the copy in the command buffer being recorded, submitting it and waiting for the whole
// main-queue backlog. 0: off; 1: only when every write already completed; 2: also when the writers are
// submitted but still running (waits for the latest writer's tick first). The copied bytes, their
// publication and the memory-tracker state are the same; later main-queue writes to them wait for
// the copy (NoteBufferWrite). Interrupts, labels and command order are untouched.
static uint32_t SyncSideReads() {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_SYNC_SIDE_READS");
		return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 2u;
	}();
	return mode;
}

bool BufferCache::ReadWindowOnSideQueue(Buffer& buffer, uint64_t begin, uint64_t size, uint64_t need,
                                        uint64_t need_size) {
	if (buffer.IsImported()) {
		WaitPendingPublishes(begin, size);
		(void)PublishImported(begin, size, true, nullptr);
		return true;
	}
	const auto mode = SyncSideReads();
	if (mode == 0 || m_readback_queue == nullptr) {
		return false;
	}
	const auto latest = LatestWriteTick(begin, size);
	if (latest == UINT64_MAX) {
		return false;
	}
	if (latest != 0 && !m_scheduler.IsFree(latest)) {
		if (mode < 2) {
			return false;
		}
		m_scheduler.Wait(latest);
	}
	// The publication below leaves the pages of eager downloads in flight marked: only the bytes read wait for them.
	const bool narrow = need_size != 0 && EagerReadback::Mode() == 1;
	WaitPendingPublishes(begin, size, !narrow);
	if (narrow) {
		WaitEager(begin, size, EagerWait::BeforeCopy);
	}
	auto done = DownloadForFault(buffer, begin, size, true);
	if (done == nullptr) {
		// No GPU-written byte left in the window: nothing to publish.
		UnmarkExceptEager(begin, size);
		if (narrow) {
			WaitEager(need, need_size, EagerWait::Read);
		}
		return true;
	}
	if (done->side_tick != 0) {
		PerfStats::ScopedTimer timer(PerfStats::Counter::SideReadNs, PerfStats::Counter::SideReadCount);
		m_readback_queue->Wait(done->side_tick);
		done->side_publish();
		if (narrow) {
			WaitEager(need, need_size, EagerWait::Read);
		}
		return true;
	}
	// No ring space: the main queue copies the window, published by a priority operation.
	const auto tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(tick);
	m_scheduler.WaitPriorityOperations(tick); // the eager publications queued before it ran too
	done->Wait();
	return true;
}

void BufferCache::UnmarkExceptEager(uint64_t vaddr, uint64_t size) {
	RangeSet clear;
	clear.Add(vaddr, size);
	if (m_eager) {
		std::lock_guard lock(m_eager_mutex);
		for (const auto& entry: m_eager_publishes) {
			entry->ranges.ForEachInRange(vaddr, size, [&](uint64_t b, uint64_t e) { clear.Subtract(b, e - b); });
		}
	}
	clear.ForEach([&](uint64_t b, uint64_t e) { m_memory_tracker.UnmarkRegionAsGpuModified(b, e - b); });
}

void BufferCache::WaitEager(uint64_t vaddr, uint64_t size, EagerWait kind) {
	std::vector<std::shared_ptr<ReadbackCompletion>> held;
	{
		std::lock_guard lock(m_eager_mutex);
		for (const auto& entry: m_eager_publishes) {
			if (EagerMustWait(kind, entry->bytes, entry->keep, vaddr, size)) {
				held.push_back(entry->done);
			}
		}
	}
	for (const auto& done: held) {
		done->Wait();
	}
}

bool BufferCache::WritesComplete(uint64_t vaddr, uint64_t size) {
	uint64_t latest = 0;
	for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
		if (!decltype(m_write_ticks)::IsValidPage(chunk)) {
			return false;
		}
		if (const auto* tick = m_write_ticks.Find(chunk); tick != nullptr) {
			latest = std::max(latest, *tick);
		}
	}
	if (latest >= m_scheduler.CurrentTick()) {
		return false; // written by the command buffer being recorded
	}
	return latest == 0 || m_scheduler.IsFree(latest);
}

template <bool async>
bool BufferCache::DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size) {
	// Synchronous: the priority operations of this submission, waited for below, run after the eager
	// publications queued before it (=2 dirties their bytes again: those are waited for first).
	WaitPendingPublishes(vaddr, size, async || EagerReadback::Mode() == 2);
	if (buffer.IsImported()) {
		return PublishImported(vaddr, size, true, nullptr);
	}
	Common::UniqueFunction<void> publish;
	if (!RecordDownload(buffer, vaddr, size, publish)) {
		if constexpr (!async) {
			WaitPendingPublishes(vaddr, size); // nothing submitted to wait behind: eager bytes must land first
		}
		return false;
	}
	if constexpr (async) {
		m_scheduler.DeferPriorityOperation(std::move(publish), Common::AlignDown(buffer.CpuAddress(), TRACKER_PAGE_SIZE),
		                                   Common::AlignUp(buffer.CpuAddress() + buffer.Size(), TRACKER_PAGE_SIZE));
	} else {
		const auto tick = m_scheduler.CurrentTick();
		{
			MemTrackProf::Timer timer(MemTrackProf::Counter::DownloadSyncNs, MemTrackProf::Counter::DownloadSyncCount);
			m_sync_download++; // KYTY_EAGER_READBACK leaves this submission alone (EagerRecord)
			m_scheduler.Wait(tick);
			m_sync_download--;
			m_scheduler.WaitPriorityOperations(tick);
		}
		publish();
	}
	return true;
}

// A download can reach past the guest mapping (unmapped holes after a VMA): only the mapped
// prefix is written back, and a prefix without host backing is skipped.
static void WriteDownloadBacking(uint64_t guest, const uint8_t* host, uint64_t size) {
	if (EagerReadback::Mode() == 2) [[unlikely]] {
		EagerReadback::Verify(guest, host, size);
	}
	const auto writable = Libs::LibKernel::Memory::TryClampRangeSize(guest, size);
	// KYTY_FEX_FIXTURE_ALIAS_READ: a missing, truncated or refused prefix loses GPU bytes; refuse before the tracker is cleaned or
	// the publication acknowledged.
	if (Common::GuestMemory::AliasReadFixture()) {
		if (writable != size || !Libs::LibKernel::Memory::TryWriteBacking(guest, host, size)) {
			Libs::LibKernel::Memory::AliasReadRefuseTerminal(Libs::LibKernel::Memory::AliasReadRefusal::PublishLost, "buffer_publish", guest, size);
		}
		return;
	}
	if (writable == 0) {
		LOGF("BufferCache: skipped GPU download into unmapped guest addr=0x%016" PRIx64
		     " size=0x%016" PRIx64 "\n",
		     guest, size);
		return;
	}
	if (!Libs::LibKernel::Memory::TryWriteBacking(guest, host, writable)) {
		LOGF("BufferCache: skipped GPU download write without host backing addr=0x%016" PRIx64
		     " size=0x%016" PRIx64 "\n",
		     guest, writable);
	}
}

std::shared_ptr<BufferCache::ReadbackCompletion> BufferCache::DownloadForFault(Buffer&  buffer,
                                                                              uint64_t vaddr,
                                                                              uint64_t size,
                                                                              bool     side_ok) {
	if (side_ok && m_readback_queue != nullptr) {
		std::vector<vk::BufferCopy> copies;
		uint64_t                    total_size = 0;
		CollectDownload(buffer, vaddr, size, copies, total_size);
		if (copies.empty()) {
			return nullptr;
		}
		auto     done   = std::make_shared<ReadbackCompletion>();
		uint64_t offset = 0;
		uint64_t seq    = 0;
		if (m_readback_queue->Allocate(total_size, offset, seq)) {
			for (auto& copy: copies) {
				copy.dstOffset += offset;
			}
			auto&      ring    = m_readback_queue->Ring();
			const auto command = m_readback_queue->Begin();
			command.copyBuffer(buffer.Handle(), ring.Handle(), static_cast<uint32_t>(copies.size()),
			                   copies.data());
			vk::BufferMemoryBarrier after {};
			after.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
			after.dstAccessMask       = vk::AccessFlagBits::eHostRead;
			after.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			after.buffer              = ring.Handle();
			after.offset              = offset;
			after.size                = Common::AlignUp(total_size, 256);
			command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
			                        vk::PipelineStageFlagBits::eHost, {}, 0, nullptr, 1, &after, 0,
			                        nullptr);
			auto& master    = m_scheduler.GetMasterSemaphore();
			done->side_tick = m_readback_queue->Submit(master.Handle(), master.KnownGpuTick());
			// Later main-queue writes to these bytes wait for the copy (NoteBufferWrite).
			m_side_copies.push_back({vaddr, vaddr + size, done->side_tick});
			{
				std::lock_guard lock(m_pending_mutex);
				m_pending_publishes.push_back({vaddr, vaddr + size, 0, done, true});
			}
			const auto  buffer_address = buffer.CpuAddress();
			auto* const mapped         = ring.Mapped().data() + offset;
			auto* const raw_done       = done.get();
			done->side_publish = [this, vaddr, size, raw_done, seq, offset, total_size, buffer_address,
			                      mapped, copies = std::move(copies)] {
				auto& ring = m_readback_queue->Ring();
				ring.Invalidate(offset, Common::AlignUp(total_size, 256));
				for (const auto& copy: copies) {
					WriteDownloadBacking(buffer_address + copy.srcOffset,
					                     mapped + (copy.dstOffset - offset), copy.size);
				}
				m_readback_queue->Release(seq);
				UnmarkExceptEager(vaddr, size);
				{
					std::lock_guard lock(m_pending_mutex);
					std::erase_if(m_pending_publishes, [&](const PendingPublish& pending) {
						return pending.done.get() == raw_done;
					});
				}
				raw_done->Signal();
			};
			return done;
		}
		// No ring space: the main queue copies these ranges.
		return DownloadCollected(buffer, vaddr, size, std::move(copies), total_size, std::move(done));
	}
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	CollectDownload(buffer, vaddr, size, copies, total_size);
	if (copies.empty()) {
		return nullptr;
	}
	return DownloadCollected(buffer, vaddr, size, std::move(copies), total_size,
	                         std::make_shared<ReadbackCompletion>());
}

std::shared_ptr<BufferCache::ReadbackCompletion>
BufferCache::DownloadCollected(Buffer& buffer, uint64_t vaddr, uint64_t size,
                               std::vector<vk::BufferCopy> copies, uint64_t total_size,
                               std::shared_ptr<ReadbackCompletion> done) {
	Common::UniqueFunction<void> publish;
	RecordCollected(buffer, std::move(copies), total_size, publish);
	{
		std::lock_guard lock(m_pending_mutex);
		m_pending_publishes.push_back({vaddr, vaddr + size, m_scheduler.CurrentTick(), done});
	}
	// Runs once the copy's command buffer completed. The pages keep their GPU ownership (and
	// protection) until the bytes are published; GPU-thread users of the range wait for this.
	m_scheduler.DeferPriorityOperation(
	    [this, vaddr, size, done, publish = std::move(publish)]() mutable {
		    publish();
		    m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, size);
		    {
			    std::lock_guard lock(m_pending_mutex);
			    std::erase_if(m_pending_publishes,
			                  [&](const PendingPublish& pending) { return pending.done == done; });
		    }
		    done->Signal();
	    },
	    Common::AlignDown(std::min(vaddr, buffer.CpuAddress()), TRACKER_PAGE_SIZE),
	    Common::AlignUp(std::max(vaddr + size, buffer.CpuAddress() + buffer.Size()), TRACKER_PAGE_SIZE));
	m_scheduler.Flush();
	return done;
}

bool BufferCache::RecordDownload(Buffer& buffer, uint64_t vaddr, uint64_t size,
                                 Common::UniqueFunction<void>& publish_out) {
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	CollectDownload(buffer, vaddr, size, copies, total_size);
	if (copies.empty()) {
		return false;
	}
	RecordCollected(buffer, std::move(copies), total_size, publish_out);
	return true;
}

void BufferCache::CollectDownload(Buffer& buffer, uint64_t vaddr, uint64_t size,
                                  std::vector<vk::BufferCopy>& copies, uint64_t& total_size) {
	const auto buffer_address = buffer.CpuAddress();
	m_memory_tracker.ForEachDownloadRange<false>(
	    vaddr, size, [&](uint64_t address, uint64_t bytes) noexcept {
		    std::lock_guard ranges_lock(m_gpu_ranges_mutex);
		    m_memory_tracker.ValidateGpuDirtyPages(m_gpu_modified_ranges, address, bytes,
		                                           "buffer download");
		    m_gpu_modified_ranges.ForEachInRange(address, bytes, [&](uint64_t start, uint64_t end) {
			    copies.emplace_back(start - buffer_address, total_size, end - start);
			    // Start each packed range on its own 64-byte cache line.
			    total_size += Common::AlignUp(end - start, 64);
		    });
		    m_gpu_modified_ranges.Subtract(address, bytes);
		    ForgetColorMetadataChecks(address, bytes, false);
	    });
	if (!copies.empty()) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferDownloadBytes, total_size);
		MemTrackProf::Add(MemTrackProf::Counter::DownloadBytes, total_size);
		MemTrackProf::Add(MemTrackProf::Counter::DownloadCount, 1);
	}
}

// Around copies from cached buffers to host memory: every earlier write is visible to them and later
// writes of the copied bytes run after them (before), then the host may read the copies (after).
void BufferCache::DownloadBarrier(bool before) {
	auto&             command = m_scheduler.Current();
	vk::MemoryBarrier barrier {};
	if (before) {
		command.EndRendering();
		barrier.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
		command.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
		                                 vk::PipelineStageFlagBits::eTransfer, {}, 1, &barrier, 0, nullptr, 0,
		                                 nullptr);
	} else {
		barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
		command.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                                 vk::PipelineStageFlagBits::eAllCommands |
		                                     vk::PipelineStageFlagBits::eHost,
		                                 {}, 1, &barrier, 0, nullptr, 0, nullptr);
	}
}

void BufferCache::RecordCollected(Buffer& buffer, std::vector<vk::BufferCopy> copies,
                                  uint64_t total_size, Common::UniqueFunction<void>& publish_out,
                                  bool may_wait, bool barriers) {
	const auto buffer_address = buffer.CpuAddress();
	auto [mapped, offset] = m_download_buffer.Map(total_size, 64, may_wait);
	std::unique_ptr<Buffer> temporary;
	if (mapped == nullptr) {
		if (!may_wait) {
			EagerReadback::S().temporaries.fetch_add(1, std::memory_order_relaxed);
		}
		temporary = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                     vk::BufferUsageFlagBits::eTransferDst, total_size);
		mapped = temporary->Mapped().data();
	} else {
		m_download_buffer.Commit();
	}
	auto& download = temporary ? *temporary : m_download_buffer;
	for (auto& copy: copies) {
		copy.dstOffset += offset;
		NoteTouch(buffer_address + copy.srcOffset, copy.size);
	}

	if (barriers) {
		DownloadBarrier(true);
	}
	m_scheduler.Current().Handle().copyBuffer(buffer.Handle(), download.Handle(),
	                                          static_cast<uint32_t>(copies.size()), copies.data());
	if (barriers) {
		DownloadBarrier(false);
	}
	if (temporary) {
		m_scheduler.DeferRelease([owner = std::move(temporary)]() mutable { owner.reset(); });
	}
	publish_out = [mapped, offset, total_size, buffer_address, download = &download, copies = std::move(copies)] {
		download->Invalidate(offset, total_size);
		for (const auto& copy: copies) {
			WriteDownloadBacking(buffer_address + copy.srcOffset, mapped + (copy.dstOffset - offset),
			                     copy.size);
		}
	};
}

// KYTY_REPROTECT_BATCH: 1 (default, also when unset) = on, 0 = off, 2 = on with checks; other
// values = off.
static int ReprotectBatchMode() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_REPROTECT_BATCH");
		const auto  v     = value != nullptr ? std::strtol(value, nullptr, 10) : 1;
		return v == 1 || v == 2 ? static_cast<int>(v) : 0;
	}));
	return mode;
}

// KYTY_WRITTEN_SYNC_DEFER (default 1, 0 = off; ALT flag "written_sync_defer"): with the reprotect
// batch, a written synchronization inside a packet handler called by the command processor's packet
// loop records the no-access protection that makes the range GPU-owned instead of making one host
// call per run; the protections recorded for one packet are applied together, merged, as its handler
// returns (GuestGpu::FlushWrittenProtect), and by every batch flush. The next packet's direct reads
// of guest memory (descriptors, indirect arguments, command data) then fault as before, and nothing
// runs on the GPU or becomes visible to the guest in between. Within the packet a read sees the
// bytes from before its GPU write, which runs later; a guest write still faults (the pages stay
// read-only). The CP pipeline back thread and handlers called directly do not defer.
static bool WrittenSyncDefer() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_WRITTEN_SYNC_DEFER");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}();
	return enabled && !PerfStats::AbOff("written_sync_defer");
}

// KYTY_STREAM_HOST_CACHED (default 1, 0 = old ring): the per-draw stream ring (ObtainBuffer copies,
// flattened SRTs, shader data, index data) in cached host memory instead of device-local host-visible
// (ReBAR) memory. Write-combined stores stall the memory accesses after them; cached ones do not, and
// the GPU reads the ring over the bus. Idea and first measure: BryanKAdams (a25a2b97b).
static bool StreamHostCached(const GraphicContext& graphics) {
	const char* value = std::getenv("KYTY_STREAM_HOST_CACHED");
	if (value != nullptr && std::strtol(value, nullptr, 10) == 0) {
		return false;
	}
	constexpr vk::MemoryPropertyFlags cached =
	    vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCached;
	const auto& memory = graphics.physical_device_memory_properties;
	for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
		if ((memory.memoryTypes[i].propertyFlags & cached) == cached) {
			return true;
		}
	}
	std::printf("BufferCache: KYTY_STREAM_HOST_CACHED: no host-cached memory type, stream ring "
	            "kept in its default memory\n");
	std::fflush(stdout);
	return false;
}

// KYTY_AB_FLAG=stream_host_cached: the forced-off arm copies into m_stream_default. Each ring waits
// for its own in-flight ranges, so switching between frames is safe. The tiler keeps the ring it
// got at startup. With KYTY_STREAM_HOST_CACHED=0 (or no host-cached type) no second ring is made and
// both arms use the default ring.
StreamBuffer& BufferCache::StreamRing() noexcept {
	return m_stream_default != nullptr && PerfStats::AbOff("stream_host_cached") ? *m_stream_default
	                                                                              : m_stream_buffer;
}

BufferCache::BufferCache(GraphicContext& graphics, CommandScheduler& scheduler,
                         PageManager& page_manager, TextureCache& texture_cache)
    : m_graphics(graphics), m_scheduler(scheduler), m_fault_manager(graphics, scheduler, *this),
      m_gds_buffer(graphics, scheduler, MemoryUsage::Stream, 0, AllFlags, GdsBufferSize),
      m_bda_pagetable_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 0, AllFlags,
                             BDA_PAGETABLE_SIZE),
      m_memory_tracker(page_manager),
      m_staging_buffer(graphics, scheduler, MemoryUsage::Upload, 512 * MiB),
      m_stream_host_cached(StreamHostCached(graphics)),
      m_stream_buffer(graphics, scheduler, MemoryUsage::Stream, 64 * MiB, m_stream_host_cached),
      m_download_buffer(graphics, scheduler, MemoryUsage::Download, 64 * MiB),
      m_device_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 128 * MiB),
      m_texture_cache(texture_cache) {
	std::memset(m_gds_buffer.Mapped().data(), 0, static_cast<size_t>(m_gds_buffer.Size()));
	m_gds_buffer.Flush(0, m_gds_buffer.Size());
	SetVulkanObjectNameF(m_graphics.device, m_bda_pagetable_buffer.Handle(),
	                     "BDA Page Table Buffer");
	m_scheduler.BeginCommand();
	for (auto* buffer: {&m_bda_pagetable_buffer, m_fault_manager.GetFaultBuffer()}) {
		buffer->Fill(0, buffer->Size(), 0);
	}
	const auto null_id =
	    m_slot_buffers.insert(m_graphics, m_scheduler, m_graphics.null_descriptor_enabled ? MemoryUsage::DeviceLocal : MemoryUsage::Stream, 0, AllFlags, 16);
	EXIT_IF(null_id != NULL_BUFFER_ID);
	// Bound in place of a missing guest buffer, so a read must see zeros.
	if (!m_graphics.null_descriptor_enabled) {
		auto& buffer = GetBuffer(null_id);
		std::memset(buffer.Mapped().data(), 0, static_cast<size_t>(buffer.Size()));
		buffer.Flush(0, buffer.Size());
	} else {
		auto& buffer = GetBuffer(null_id);
		buffer.Fill(0, buffer.Size(), 0);
	}
	SetVulkanObjectNameF(m_graphics.device, GetBuffer(null_id).Handle(), "Kyty.NullBuffer");
	if (m_stream_host_cached && PerfStats::AbDrives("stream_host_cached")) {
		m_stream_default =
		    std::make_unique<StreamBuffer>(graphics, scheduler, MemoryUsage::Stream, 64 * MiB);
		// Vulkan memory property bits: 1 device-local, 2 host-visible, 4 coherent, 8 cached.
		std::printf("BufferCache: stream_host_cached A/B: ring memory 0x%x, default ring memory 0x%x\n",
		            m_stream_buffer.MemoryProperties(), m_stream_default->MemoryProperties());
		std::fflush(stdout);
	}
	if (graphics.readback_queue != nullptr && AsyncFaultReadbacks()) {
		m_readback_queue = std::make_unique<ReadbackQueue>(graphics, scheduler);
	}
	m_reprotect_batch = ReprotectBatchEnabled() && m_staging_buffer.IsCoherent();
	if (ReprotectBatchMode() == 2) {
		PageManager::SetDeferredVerify(true);
	}
	if (graphics.host_memory_import_enabled) {
		m_import = std::make_unique<HostImport>(graphics);
		if (!m_import->Valid()) {
			m_import.reset();
			graphics.host_memory_import_enabled = false; // no host barrier at each submission
			Log::WriteToConsoleAndLog(
			    EopAtGpu::WithdrawTitleDefault()
			        ? "GPU: KYTY_MEM_IMPORT unavailable: no guest memory backing; buffers stay in device memory, "
			          "KYTY_EOP_AT_GPU of the title list off.\n"
			        : "GPU: KYTY_MEM_IMPORT unavailable: no guest memory backing; buffers stay in device memory, "
			          "explicit KYTY_EOP_AT_GPU kept.\n");
		}
	}
	if (m_import && LateRead::WatchMode() != 0) {
		g_cpu_dirty_hook = LateRead::BeforeCpuDirty;
	}
	if (graphics.guest_compute_read_import && graphics.host_import_alignment) {
		vk::PhysicalDeviceExternalBufferInfo info {};
		info.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc;
		info.handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT;
		const auto features = graphics.physical_device.getExternalBufferProperties(info).externalMemoryProperties.externalMemoryFeatures;
		auto importer = std::make_unique<HostImport>(graphics, true);
		if (importer->Valid() && (features & vk::ExternalMemoryFeatureFlagBits::eImportable) &&
		    !(features & vk::ExternalMemoryFeatureFlagBits::eDedicatedOnly)) {
			m_guest_compute_read_import = std::move(importer);
		}
	}
	// KYTY_FEX_FIXTURE_ALIAS_READ: side readbacks and host imports publish outside the alias admission and are not covered.
	if (Common::GuestMemory::AliasReadFixture() && (m_readback_queue || m_import || m_guest_compute_read_import)) {
		LibKernel::Memory::PrintAliasReadCounters();
		EXIT("ALIAS_READ refuse=config: needs KYTY_READBACK_QUEUE=0, no KYTY_MEM_IMPORT, no guest compute read import\n");
	}
	if (m_import) {
		g_import_cache.store(this, std::memory_order_release);
	}
	if (EagerReadback::Mode() != 0) {
		m_eager = Common::GuestMemory::base == 0 && AsyncFaultReadbacks() && !m_import;
		if (m_eager) {
			m_scheduler.SetLatePreSubmit([](void* context) { static_cast<BufferCache*>(context)->EagerRecord(); },
			                             this);
		}
		std::printf("BufferCache: KYTY_EAGER_READBACK=%d %s\n", EagerReadback::Mode(),
		            m_eager ? "on" : "off (needs asynchronous fault readbacks, no KYTY_MEM_IMPORT)");
		std::fflush(stdout);
	}
	if (!m_graphics.CanReportMemoryUsage()) {
		return;
	}
	constexpr int64_t GiB              = 1024ll * 1024 * 1024;
	constexpr int64_t target_threshold = 8 * GiB;
	const auto        budget =
	    static_cast<int64_t>(std::min<uint64_t>(m_graphics.GetTotalMemoryBudget(), INT64_MAX));
	const auto threshold = std::min(budget, target_threshold);
	const auto expected  = std::min(budget - 6 * threshold / 10, budget - GiB);
	const auto critical  = std::min(budget - 2 * threshold / 10, budget - GiB / 2);
	m_trigger_gc_memory  = static_cast<uint64_t>(std::max<int64_t>(expected, GiB));
	m_critical_gc_memory = static_cast<uint64_t>(std::max<int64_t>(critical, 2 * GiB));
}

BufferCache::~BufferCache() {
	g_cpu_dirty_hook = nullptr;
	BufferCache* self = this;
	(void)g_import_cache.compare_exchange_strong(self, nullptr);
	if (!m_gpu_modified_ranges.Empty()) {
		EXIT("BufferCache: destroyed with pending GPU-modified ranges\n");
	}
	for (const auto& [vaddr, id]: m_buffers) {
		(void)vaddr;
		const auto& buffer = m_slot_buffers[id];
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			EXIT("BufferCache: destroyed with GPU-modified buffer\n");
		}
	}
}

void BufferCache::RetireGuestDrawBacking(uint64_t address,uint64_t size,bool retired) {
    if (!GuestGpu::IsGpuThread() || !GuestRange{address,size}.Valid()) EXIT("GUEST_DRAW_REFUSED phase=buffer_retirement\n");
    std::vector<BufferId> owners;
    for (const auto& [base,id]:m_buffers) {
        const auto& buffer=m_slot_buffers[id];
        if (base<address+size && address<base+buffer.Size()) owners.push_back(id);
    }
    for (auto id:owners) DeleteBuffer(id,retired);
    m_memory_tracker.ReleaseUnownedRegion(address,size);
 if(m_scheduler.Context().GuestComputeOwner()) { std::lock_guard ranges(m_gpu_ranges_mutex);m_gpu_modified_ranges.Subtract(address,size); }
}

void BufferCache::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	MemTrackProf::Add(MemTrackProf::Counter::InvalidateCount, 1);
	MemTrackProf::Add(MemTrackProf::Counter::InvalidateBytes, size);
	// Queued before the pages of each region turn writable, as in InvalidateFaultMemory; then again for the
	// regions without a tracker.
	m_memory_tracker.InvalidateRegion(
	    vaddr, size, [this, vaddr, size] { ReadMemory(vaddr, size, true); },
	    [this, vaddr, size] { QueueBdaSync(vaddr, size); });
	QueueBdaSync(vaddr, size);
}

void BufferCache::InvalidateWrittenBack(uint64_t vaddr, uint64_t size) {
	// shortcut: a page also holding GPU-written buffer bytes keeps its old copy of the image, split
	// the page by byte range if a game shows it.
	m_memory_tracker.MarkRegionAsCpuModifiedExceptGpu(vaddr, size);
	QueueBdaSync(vaddr, size);
}

void BufferCache::ReadMemory(uint64_t vaddr, uint64_t size, bool is_write) {
	if (!GuestGpu::IsGpuThread() && CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported buffer readback from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	m_scheduler.Context().GetGpu().SendCommandSync([this, vaddr, size, is_write] {
		MemTrackProf::Timer timer(MemTrackProf::Counter::FaultCmdNs, MemTrackProf::Counter::FaultCmdCount);
		EagerNoteRead(vaddr, size);
		// A write releases the GPU's pages and claims them for the CPU in one critical section.
		// As two calls, a buffer synchronization on another thread could mark a page GPU-dirty in
		// between, and the CPU claim exits on "CPU dirty state conflicts with GPU dirty state".
		// The guest writes these bytes, so what the GPU wrote there is superseded.
		const auto take_for_cpu = [&] {
			const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
			{
				std::lock_guard ranges_lock(m_gpu_ranges_mutex);
				m_gpu_modified_ranges.Subtract(begin, Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE) - begin);
			}
			m_memory_tracker.ReleaseUnownedRegion(vaddr, size);
			QueueBdaSync(vaddr, size);
		};
		if (is_write && !IsRegionRegistered(vaddr, size)) {
			// Cache buffers cover whole tracker pages, so this range has nothing to download.
			take_for_cpu();
			return;
		}
		auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
		if (DownloadBufferMemory<false>(buffer, vaddr, size) && !is_write) {
			m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, size);
		}
		if (is_write) {
			take_for_cpu();
		}
	},LibKernel::Memory::CommandOriginGuest::ReadMemory,Common::AlignDown(vaddr, TRACKER_PAGE_SIZE),
	   Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE) - Common::AlignDown(vaddr, TRACKER_PAGE_SIZE));
}

bool BufferCache::AsyncFaultReadbacks() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_ASYNC_READBACK");
		// Default on; KYTY_ASYNC_READBACK=0 restores synchronous readbacks (and, by default, turns
		// compute preemption and the readback queue off with them).
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}));
	return enabled;
}

namespace {

// KYTY_READBACK_WINDOW_KIB (default 4096, rounded down to a power of two, at most 64 MiB; 0
// restores page-sized readbacks): bytes published around a guest memory fault.
uint64_t ReadbackWindowBytes() {
	static const uint64_t bytes = [] {
		const char* value = std::getenv("KYTY_READBACK_WINDOW_KIB");
		const auto  kib   = value != nullptr ? std::strtoull(value, nullptr, 10) : 4096ull;
		const auto  size  = std::bit_floor(std::min<uint64_t>(kib, 64ull * 1024ull) * 1024ull);
		return std::max<uint64_t>(size, TRACKER_PAGE_SIZE);
	}();
	return bytes;
}

} // namespace

namespace LateRead {
namespace {

int Watch() {
	static const int mode = [] {
		const char* import = std::getenv("KYTY_MEM_IMPORT");
		const char* value  = std::getenv("KYTY_MEM_IMPORT_WATCH");
		if (import == nullptr || std::strtol(import, nullptr, 10) == 0 || value == nullptr) {
			return 0;
		}
		return std::strtol(value, nullptr, 10) == 1 ? 1 : 0;
	}();
	return mode;
}

// KYTY_LATE_READ_PROF=N checks one batch in N. Unset with KYTY_MEM_IMPORT on, the safety net of the
// imported buffers samples one batch in KYTY_MEM_IMPORT_NET (default 16, 0 = off), or every batch with
// KYTY_MEM_IMPORT_WATCH.
int SamplePeriod() {
	static std::atomic<int64_t> period_once {Common::OnceUnset};
	const auto period = static_cast<int>(Common::Once(period_once, [] {
		const auto number = [](const char* value) {
			return std::max(0, static_cast<int>(std::strtol(value, nullptr, 10)));
		};
		const char* value = std::getenv("KYTY_LATE_READ_PROF");
		if (value != nullptr) {
			return number(value);
		}
		const char* import = std::getenv("KYTY_MEM_IMPORT");
		if (import == nullptr || number(import) == 0) {
			return 0;
		}
		if (Watch() != 0) {
			return 1;
		}
		const char* net = std::getenv("KYTY_MEM_IMPORT_NET");
		return net != nullptr ? number(net) : 16;
	}));
	return period;
}

// The detector runs only as the import safety net (KYTY_LATE_READ_PROF unset).
bool NetOnly() {
	static const bool net = std::getenv("KYTY_LATE_READ_PROF") == nullptr;
	return net;
}

uint64_t WfaultDelayNs() {
	static const uint64_t ns = [] {
		const char* value = std::getenv("KYTY_WFAULT_DELAY_US");
		return value != nullptr ? std::strtoull(value, nullptr, 10) * 1000ull : 0ull;
	}();
	return ns;
}

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

// Stream: small CPU-modified read copied into the stream buffer. Ring: cache buffer created or grown
// by a stream leap (rings the CPU keeps writing). Fixed: any other cache buffer.
enum Path : uint8_t { PathStream, PathRing, PathFixed, PathCount };
constexpr std::array<const char*, PathCount> PathNames {"stream", "ring", "fixed"};
constexpr std::array<const char*, static_cast<size_t>(Site::Count)> SiteNames {"-", "vtx", "idx", "desc",
                                                                               "ind"};

// Ranges up to this size keep a copy of their bytes: a change is then split into differing runs, each
// attributed to the logged writes covering it. Larger ones keep a hash only.
constexpr uint64_t MaxCopy = 1ull << 20u;

struct Entry {
	uint64_t             vaddr = 0, size = 0, hash = 0, seq = 0; // hash 0: unreadable
	Path                 path = PathFixed;
	Site                 site = Site::None;
	std::vector<uint8_t> bytes;                            // size <= MaxCopy
	uint64_t             buffer_vaddr = 0, buffer_size = 0; // imported buffer holding it, else 0
	// KYTY_MEM_IMPORT_WATCH: the bytes just before the guest's first write to one of its pages.
	bool                 snapped   = false;
	uint64_t             snap_hash = 0; // like hash
	std::vector<uint8_t> snap;
};

// KYTY_MEM_IMPORT_WATCH: a watched range (no bytes). Its pages stay write-protected from its first
// binding until the guest is about to write one of them, so a new binding only moves its check to the
// new batch. Pending: a batch still has to check it; otherwise it is only armed (checked, pages still
// protected), and a guest write just drops it.
struct Live {
	Entry    entry;
	uint64_t last_batch = 0;
	bool     pending    = true;
};

// The ranges bound since a seal: copied at bind (period net, reference) or watched.
struct Batch {
	uint64_t                           index = 0;
	std::deque<Entry>                  entries;
	std::vector<std::shared_ptr<Live>> touched;
};

struct Key {
	uint64_t vaddr = 0, size = 0;
	bool     operator==(const Key&) const = default;
};
struct KeyHash {
	size_t operator()(const Key& key) const noexcept {
		return std::hash<uint64_t> {}(key.vaddr * 0x9E3779B97F4A7C15ull ^ key.size);
	}
};

// guest: some changed byte is covered by no logged write. cp: every changed byte is covered, some by
// a command-processor write. backing: covered by backing writes only. big: a hashed-only range changed
// under a logged write (not split).
struct Cell {
	uint64_t n = 0, bytes = 0, guest = 0, guest_bytes = 0, guest_diff = 0, cp = 0, cp_bytes = 0,
	         backing = 0, big = 0, unread = 0;
};

struct Changed {
	uint64_t guest = 0, cp = 0;
	Path     path = PathFixed;
	Site     site = Site::None;
};

struct Write {
	uint64_t seq = 0, vaddr = 0, size = 0;
	bool     cp = false;
};

struct State {
	std::mutex                          mutex; // everything but the write log
	std::shared_ptr<Batch>              open = std::make_shared<Batch>();
	std::unordered_set<Key, KeyHash>    seen; // copied ranges of the open batch
	std::unordered_map<Key, std::shared_ptr<Live>, KeyHash> live;   // watched ranges by range
	std::unordered_map<uint64_t, std::vector<Live*>>        chunks; // ... by 64 KiB chunk (write hook)
	std::vector<Live*>                                      drops;  // write hook scratch
	uint64_t                            batch_index = 0;
	bool                                sampled     = true;
	std::array<std::array<Cell, static_cast<size_t>(Site::Count)>, PathCount> cells {};
	std::unordered_map<Key, Changed, KeyHash> changed;
	uint64_t batches = 0, checked = 0, bind_ns = 0, check_ns = 0, lost = 0, latency_ns = 0;
	// KYTY_MEM_IMPORT_WATCH: bind-time protection, write hooks (guest threads), entries copied by them;
	// guest verdicts of the copy at bind (with KYTY_LATE_READ_PROF) and of the watch; watched ranges new,
	// extended (bound again before any write) and checked.
	uint64_t protect_ns = 0, hooks = 0, hook_ns = 0, snaps = 0, ref_guest = 0, watch_guest = 0, fresh = 0,
	         extended = 0, judged = 0, dropped_armed = 0, bind_calls = 0;
	std::atomic<uint64_t> backing_ns {0}; // NoteBackingWrite
	std::vector<Key> demote; // imported buffers the guest rewrote under the GPU (back to copies)
	uint64_t         demoted = 0;

	std::mutex            log_mutex;
	std::deque<Write>     log;
	std::atomic<uint64_t> seq {0};
	uint64_t              dropped_seq = 0; // writes up to it left the log
};

State& S() {
	static State state;
	return state;
}

thread_local Site     t_site = Site::None;
std::atomic<uint64_t> g_wfault_delayed {0};

// XXH3 of guest bytes read from the backing (never faults); `overlay`: with the pending labels, as an
// upload recorded now sees them. 0 when unreadable.
uint64_t Hash(uint64_t vaddr, uint64_t size, bool overlay) {
	thread_local std::vector<uint8_t> chunk(1u << 20u);
	thread_local XXH3_state_t*        state = XXH3_createState();
	XXH3_64bits_reset(state);
	for (uint64_t done = 0; done < size;) {
		const auto part = std::min<uint64_t>(size - done, chunk.size());
		if (!LibKernel::Memory::TryReadBacking(vaddr + done, chunk.data(), part)) {
			return 0;
		}
		if (overlay) {
			(void)EopAtGpu::OverlayPending(vaddr + done, chunk.data(), part);
		}
		XXH3_64bits_update(state, chunk.data(), static_cast<size_t>(part));
		done += part;
	}
	return XXH3_64bits_digest(state) | 1u;
}

// Guest bytes now, with the pending labels as an upload recorded now sees them; hash 0: unreadable.
void Copy(uint64_t vaddr, uint64_t size, std::vector<uint8_t>& bytes, uint64_t& hash) {
	if (size <= MaxCopy) {
		bytes.resize(size);
		if (LibKernel::Memory::TryReadBacking(vaddr, bytes.data(), size)) {
			if (EopAtGpu::Enabled()) {
				(void)EopAtGpu::OverlayPending(vaddr, bytes.data(), size);
			}
			hash = 1;
		}
	} else {
		hash = Hash(vaddr, size, EopAtGpu::Enabled());
	}
}

// KYTY_MEM_IMPORT_WATCH, st.mutex held: the range is watched from now (a new one) or further (same bytes).
// True for a new one: the caller write-protects its pages.
// st.mutex held: the write hook no longer finds it.
void Unchunk(State& st, const Live* live) {
	const auto& e = live->entry;
	for (auto chunk = e.vaddr >> 16u; chunk <= (e.vaddr + e.size - 1) >> 16u; chunk++) {
		if (const auto it = st.chunks.find(chunk); it != st.chunks.end()) {
			std::erase(it->second, live);
			if (it->second.empty()) {
				st.chunks.erase(it);
			}
		}
	}
}

// st.mutex held: drops it from both indexes (it may stay referenced by a batch).
void Drop(State& st, const std::shared_ptr<Live>& live) {
	Unchunk(st, live.get());
	if (const auto it = st.live.find({live->entry.vaddr, live->entry.size}); it != st.live.end() && it->second == live) {
		st.live.erase(it);
	}
}

template <typename Make>
bool Track(State& st, uint64_t vaddr, uint64_t size, Make&& make) {
	auto& slot = st.live[{vaddr, size}];
	if (slot != nullptr && !slot->entry.snapped) {
		if (!slot->pending) {
			// Armed: only writes logged from now matter (a later copy holds the earlier ones).
			slot->pending   = true;
			slot->entry.seq = st.seq.load(std::memory_order_acquire);
		} else if (slot->last_batch == st.open->index) {
			return false;
		}
		slot->last_batch = st.open->index;
		st.open->touched.push_back(slot);
		st.extended++;
		return false;
	}
	// A snapped one keeps its pending check (which then drops it); the range is watched again from here.
	slot            = std::make_shared<Live>(Live {make(), st.open->index});
	slot->entry.seq = st.seq.load(std::memory_order_acquire);
	for (auto chunk = vaddr >> 16u; chunk <= (vaddr + size - 1) >> 16u; chunk++) {
		st.chunks[chunk].push_back(slot.get());
	}
	st.open->touched.push_back(slot);
	st.fresh++;
	return true;
}

// GPU thread or CP back thread, inside ObtainBuffer of a read. True: a new watched range (protect it).
bool Bind(uint64_t vaddr, uint64_t size, Path path, uint64_t buffer_vaddr = 0, uint64_t buffer_size = 0) {
	// shortcut: only the four Scope sites are watched (vertex, index, indirect arguments, storage
	// descriptors). Imported reads never watched: texture sources (TextureCache upload), color
	// metadata checks bound for reading, DMA copy sources, ObtainBufferForImage, device-address reads
	// (SynchronizeBda), and any range with a GPU-modified page (ObtainBuffer). A guest rewrite there
	// under the GPU is neither seen nor demoted. Upgrade (a default site for reads outside a Scope)
	// once such a rewrite is measured, or before listing a title that streams textures from imported
	// memory.
	if (t_site == Site::None) {
		return false;
	}
	auto&      st   = S();
	const auto make = [&] {
		return Entry {vaddr, size, 0, 0, path, t_site, {}, buffer_vaddr, buffer_size};
	};
	// The watch alone times one call in TimedCalls: two clock reads would weigh on every binding.
	constexpr uint32_t          TimedCalls = 16;
	thread_local uint32_t       t_calls    = 0;
	const bool                  timed      = !NetOnly() || ++t_calls % TimedCalls == 0;
	const auto                  start      = timed ? NowNs() : 0;
	bool                        fresh      = false;
	if (Watch() != 0 && buffer_size != 0) {
		std::lock_guard lock(st.mutex);
		st.bind_calls++;
		fresh = Track(st, vaddr, size, make);
		if (NetOnly()) {
			st.bind_ns += timed ? (NowNs() - start) * TimedCalls : 0;
			return fresh;
		}
	}
	Entry entry = make();
	{
		std::lock_guard lock(st.mutex);
		if (!st.sampled || !st.seen.insert({vaddr, size}).second) {
			return fresh;
		}
	}
	// Taken before reading: a logged write racing with the read is attributed to its writer.
	entry.seq = st.seq.load(std::memory_order_acquire);
	Copy(vaddr, size, entry.bytes, entry.hash);
	std::lock_guard lock(st.mutex);
	st.open->entries.push_back(std::move(entry));
	st.bind_ns += timed ? (NowNs() - start) * (NetOnly() ? TimedCalls : 1) : 0;
	return fresh;
}

// The logged writes overlapping the entry since its bind read started; false when the log lost some.
bool WritesSince(const Entry& entry, std::vector<Write>& writes) {
	auto&           st = S();
	std::lock_guard lock(st.log_mutex);
	writes.clear();
	for (auto it = st.log.rbegin(); it != st.log.rend() && it->seq > entry.seq; ++it) {
		if (it->vaddr < entry.vaddr + entry.size && entry.vaddr < it->vaddr + it->size) {
			writes.push_back(*it);
		}
	}
	return entry.seq >= st.dropped_seq;
}

enum Kind : uint8_t { Same, Guest, Cp, Backing, Big, Unreadable };

// A copied entry whose bytes changed: runs of differing bytes (closer than 16 bytes are merged) not
// covered by a logged write are guest writes.
Kind Attribute(const Entry& entry, const uint8_t* before, const uint8_t* now, uint64_t& guest_diff, bool& lost) {
	thread_local std::vector<Write> writes;
	lost       = !WritesSince(entry, writes);
	bool cp    = false;
	guest_diff = 0;
	for (uint64_t i = 0; i < entry.size;) {
		if (now[i] == before[i]) {
			i++;
			continue;
		}
		auto end = i + 1;
		for (auto gap = end; gap < entry.size && gap < end + 16; gap++) {
			if (now[gap] != before[gap]) {
				end = gap + 1;
			}
		}
		const auto a       = entry.vaddr + i;
		const auto b       = entry.vaddr + end;
		bool       covered = false;
		for (const auto& w : writes) {
			if (w.vaddr < b && a < w.vaddr + w.size) {
				covered = true;
				cp |= w.cp;
			}
		}
		guest_diff += covered ? 0 : end - i;
		i = end;
	}
	return guest_diff != 0 || lost ? Guest : cp ? Cp : Backing;
}

// `before` (hash 0: unreadable; no bytes: hashed only) against the guest bytes now.
Kind Judge(const Entry& entry, const std::vector<uint8_t>& before, uint64_t before_hash, uint64_t& diff,
           bool& lost) {
	thread_local std::vector<uint8_t> now;
	thread_local std::vector<Write>   writes;
	if (before_hash == 0) {
		return Unreadable;
	}
	if (before.empty()) {
		const auto hash = Hash(entry.vaddr, entry.size, false);
		if (hash == 0) {
			return Unreadable;
		}
		if (hash == before_hash) {
			return Same;
		}
		lost            = !WritesSince(entry, writes);
		const auto kind = !lost && !writes.empty() ? Big : Guest;
		diff            = kind == Guest ? entry.size : 0;
		return kind;
	}
	now.resize(entry.size);
	if (!LibKernel::Memory::TryReadBacking(entry.vaddr, now.data(), entry.size)) {
		return Unreadable;
	}
	if (std::memcmp(now.data(), before.data(), entry.size) == 0) {
		return Same;
	}
	return Attribute(entry, before.data(), now.data(), diff, lost);
}

// Priority runner: the GPU completed the batch's work; no label released after it was delivered yet.
void Check(const std::shared_ptr<Batch>& shared, uint64_t sealed_ns) {
	auto& st = S();
	// Watched ranges last bound in this batch: the snapped ones leave the indexes, the others stay armed
	// (a write from now drops them without a copy: the GPU completed the batch).
	std::vector<std::shared_ptr<Live>> due;
	{
		std::lock_guard lock(st.mutex);
		for (const auto& live: shared->touched) {
			if (live->last_batch != shared->index) {
				continue; // bound again by a later batch, which checks it
			}
			due.push_back(live);
			live->pending = false;
			if (live->entry.snapped) {
				Drop(st, live);
			}
		}
	}
	struct Result {
		const Entry* entry = nullptr;
		Kind         kind  = Same;
		uint64_t     diff  = 0;
		bool         watch = false;
	};
	const auto          start = NowNs();
	std::vector<Result> results;
	results.reserve(shared->entries.size() + due.size());
	uint64_t lost_count = 0;
	for (const auto& entry: shared->entries) {
		Result r {&entry};
		bool   lost = false;
		r.kind      = Judge(entry, entry.bytes, entry.hash, r.diff, lost);
		lost_count += lost ? 1 : 0;
		results.push_back(r);
	}
	for (const auto& live: due) {
		// Never copied by the hook: its pages stayed write-protected, the guest did not write it.
		Result r {&live->entry, Same, 0, true};
		bool   lost = false;
		if (live->entry.snapped) {
			r.kind = Judge(live->entry, live->entry.snap, live->entry.snap_hash, r.diff, lost);
		}
		lost_count += lost ? 1 : 0;
		results.push_back(r);
	}
	std::lock_guard lock(st.mutex);
	st.checked++;
	st.lost += lost_count;
	st.latency_ns += start - sealed_ns;
	st.judged += due.size();
	for (const auto& r: results) {
		const auto& entry = *r.entry;
		auto&       cell  = st.cells[entry.path][static_cast<size_t>(entry.site)];
		cell.n++;
		cell.bytes += entry.size;
		switch (r.kind) {
			case Guest:
				cell.guest++;
				cell.guest_bytes += entry.size;
				cell.guest_diff += r.diff;
				break;
			case Cp:
				cell.cp++;
				cell.cp_bytes += entry.size;
				break;
			case Backing: cell.backing++; break;
			case Big: cell.big++; break;
			case Unreadable: cell.unread++; break;
			default: break;
		}
		if (r.kind == Guest && Watch() != 0) {
			(r.watch ? st.watch_guest : st.ref_guest)++;
		}
		if (r.kind == Guest && entry.buffer_size != 0) {
			st.demote.push_back({entry.buffer_vaddr, entry.buffer_size});
			// With both nets (KYTY_MEM_IMPORT_WATCH + KYTY_LATE_READ_PROF) the copy at bind logs "net(ref)".
			LOGF("BufferCache: KYTY_MEM_IMPORT %s: bound 0x%016" PRIx64 "+0x%" PRIx64 " %s/%s"
			     " changed=%" PRIu64 " bytes, seal->check %.2f ms\n",
			     r.watch || Watch() == 0 ? "net" : "net(ref)", entry.vaddr, entry.size, PathNames[entry.path],
			     SiteNames[static_cast<size_t>(entry.site)], r.diff,
			     static_cast<double>(start - sealed_ns) / 1e6);
		}
		if (r.kind == Guest || r.kind == Cp) {
			auto& changed = st.changed[{entry.vaddr, entry.size}];
			(r.kind == Guest ? changed.guest : changed.cp)++;
			changed.path = entry.path;
			changed.site = entry.site;
		}
	}
	st.check_ns += NowNs() - start;
}

void DelayWriteFault() {
	const auto ns = WfaultDelayNs();
	if (ns == 0) {
		return;
	}
	for (const auto end = NowNs() + ns; NowNs() < end;) {
	}
	g_wfault_delayed.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

// As the import safety net only (KYTY_LATE_READ_PROF unset): while the import is really on. Off under
// KYTY_FEX_FIXTURE_ALIAS_READ: its backing reads have no freshness proof.
bool Enabled() noexcept {
	return !Common::GuestMemory::AliasReadFixture() && SamplePeriod() != 0 && (!NetOnly() || g_import_cache.load(std::memory_order_relaxed) != nullptr);
}

int WatchMode() noexcept {
	return Watch();
}

void BeforeCpuDirty(uint64_t vaddr, uint64_t size) {
	auto&           st    = S();
	const auto      start = NowNs();
	std::lock_guard lock(st.mutex);
	for (auto chunk = vaddr >> 16u; chunk <= (vaddr + size - 1) >> 16u; chunk++) {
		const auto it = st.chunks.find(chunk);
		if (it == st.chunks.end()) {
			continue;
		}
		for (auto* live: it->second) {
			auto& e = live->entry;
			if (e.snapped || e.vaddr >= vaddr + size || vaddr >= e.vaddr + e.size) {
				continue;
			}
			if (!live->pending) {
				e.snapped = true; // once: it may sit in several chunks
				st.drops.push_back(live);
				continue;
			}
			e.snapped = true;
			Copy(e.vaddr, e.size, e.snap, e.snap_hash);
			st.snaps++;
		}
	}
	for (auto* live: st.drops) {
		Unchunk(st, live);
		const auto it = st.live.find({live->entry.vaddr, live->entry.size});
		if (it != st.live.end() && it->second.get() == live) {
			st.live.erase(it); // last reference: `live` is not used after this
		}
	}
	st.dropped_armed += st.drops.size();
	st.drops.clear();
	st.hooks++;
	st.hook_ns += NowNs() - start;
}

Scope::Scope(Site site) noexcept: m_previous(t_site) {
	t_site = site;
}

Scope::~Scope() {
	t_site = m_previous;
}

void NoteBackingWrite(uint64_t vaddr, uint64_t size, bool cp) noexcept {
	if (!Enabled() || size == 0) {
		return;
	}
	static constexpr size_t MaxLog = 1u << 20u;
	auto&                   st     = S();
	// Timed one call in 16 (as Bind).
	thread_local uint32_t   t_calls = 0;
	const bool              timed   = ++t_calls % 16 == 0;
	const auto              start   = timed ? NowNs() : 0;
	{
		std::lock_guard lock(st.log_mutex);
		const auto      seq = st.seq.fetch_add(1, std::memory_order_acq_rel) + 1;
		st.log.push_back({seq, vaddr, size, cp});
		if (st.log.size() > MaxLog) {
			st.dropped_seq = st.log.front().seq;
			st.log.pop_front();
		}
	}
	if (timed) {
		st.backing_ns.fetch_add((NowNs() - start) * 16, std::memory_order_relaxed);
	}
}

void Report(double seconds, uint64_t frames) {
	if (seconds <= 0.0) {
		return;
	}
	const double f       = static_cast<double>(std::max<uint64_t>(frames, 1));
	const auto   delayed = g_wfault_delayed.exchange(0, std::memory_order_relaxed);
	if (WfaultDelayNs() != 0) {
		std::printf("PERF wfault %.1fs: delay=%" PRIu64 "us delayed=%.0f/frame (%.2f ms/frame) frames=%" PRIu64
		            "\n",
		            seconds, WfaultDelayNs() / 1000, static_cast<double>(delayed) / f,
		            static_cast<double>(delayed * WfaultDelayNs()) / 1e6 / f, frames);
	}
	if (!Enabled()) {
		return;
	}
	auto&           st  = S();
	std::lock_guard lock(st.mutex);
	const char*     eop = std::getenv("KYTY_EOP_AT_GPU");
	std::printf("PERF lateread %.1fs period=%d eop=%s: frames=%" PRIu64 " batches=%" PRIu64 " checked=%" PRIu64
	            " bind=%.2fms/frame check=%.2fms/frame latency=%.2fms lost=%" PRIu64 " demoted=%" PRIu64 "\n",
	            seconds, SamplePeriod(), eop != nullptr ? eop : "0", frames, st.batches, st.checked,
	            static_cast<double>(st.bind_ns) / 1e6 / f, static_cast<double>(st.check_ns) / 1e6 / f,
	            st.checked != 0 ? static_cast<double>(st.latency_ns) / 1e6 / static_cast<double>(st.checked)
	                            : 0.0,
	            st.lost, st.demoted);
	const auto backing_ns = st.backing_ns.exchange(0, std::memory_order_relaxed);
	if (Watch() != 0) {
		std::printf("PERF lateread_watch %.1fs mode=%d: protect=%.2fms/frame log=%.2fms/frame hooks=%.0f/frame"
		            " hook=%.2fms/frame snaps=%.0f/frame ref_guest=%" PRIu64 " watch_guest=%" PRIu64
		            " fresh=%.0f/frame extended=%.0f/frame judged=%.0f/frame dropped=%.0f/frame calls=%.0f/frame live=%zu\n",
		            seconds, Watch(), static_cast<double>(st.protect_ns) / 1e6 / f,
		            static_cast<double>(backing_ns) / 1e6 / f, static_cast<double>(st.hooks) / f,
		            static_cast<double>(st.hook_ns) / 1e6 / f, static_cast<double>(st.snaps) / f, st.ref_guest,
		            st.watch_guest, static_cast<double>(st.fresh) / f, static_cast<double>(st.extended) / f,
		            static_cast<double>(st.judged) / f, static_cast<double>(st.dropped_armed) / f, static_cast<double>(st.bind_calls) / f,
		            st.live.size());
		st.protect_ns = st.hooks = st.hook_ns = st.snaps = st.ref_guest = st.watch_guest = 0;
		st.fresh = st.extended = st.judged = st.dropped_armed = st.bind_calls = 0;
	}
	for (size_t p = 0; p < PathCount; p++) {
		for (size_t s = 0; s < SiteNames.size(); s++) {
			const auto& c = st.cells[p][s];
			if (c.n == 0) {
				continue;
			}
			std::printf("PERF lateread_cell %s/%s: n=%" PRIu64 " bytes=%" PRIu64 " guest=%" PRIu64
			            " guest_bytes=%" PRIu64 " guest_diff=%" PRIu64 " cp=%" PRIu64 " cp_bytes=%" PRIu64
			            " backing=%" PRIu64 " big=%" PRIu64 " unread=%" PRIu64 "\n",
			            PathNames[p], SiteNames[s], c.n, c.bytes, c.guest, c.guest_bytes, c.guest_diff, c.cp,
			            c.cp_bytes, c.backing, c.big, c.unread);
		}
	}
	std::vector<std::pair<Key, Changed>> top(st.changed.begin(), st.changed.end());
	for (const bool by_guest : {true, false}) {
		const auto count = [by_guest](const Changed& c) { return by_guest ? c.guest : c.cp; };
		std::sort(top.begin(), top.end(),
		          [&](const auto& a, const auto& b) { return count(a.second) > count(b.second); });
		for (size_t i = 0; i < std::min<size_t>(top.size(), 8) && count(top[i].second) != 0; i++) {
			std::printf("PERF lateread_top %s 0x%016" PRIx64 "+0x%" PRIx64 " %s/%s count=%" PRIu64 "\n",
			            by_guest ? "guest" : "cp", top[i].first.vaddr, top[i].first.size,
			            PathNames[top[i].second.path], SiteNames[static_cast<size_t>(top[i].second.site)],
			            count(top[i].second));
		}
	}
	std::fflush(stdout);
	st.cells = {};
	st.changed.clear();
	st.batches = st.checked = st.bind_ns = st.check_ns = st.lost = st.latency_ns = st.demoted = 0;
}

} // namespace LateRead

void BufferCache::SealLateReads() {
	if (!LateRead::Enabled() || (LateRead::NetOnly() && !m_import)) {
		return;
	}
	auto&                            st = LateRead::S();
	std::shared_ptr<LateRead::Batch> batch;
	std::vector<LateRead::Key>       demote;
	bool                         sampled = false;
	{
		std::lock_guard lock(st.mutex);
		sampled = st.sampled;
		demote.swap(st.demote);
	}
	// Draws queued on the CP back before this point bind their ranges first; the back is idle for
	// the demotions too.
	if (sampled || !demote.empty()) {
		CpPipeline::Drain();
	}
	for (const auto& key: demote) {
		// Safety net (KYTY_MEM_IMPORT): the guest rewrote bytes of this imported buffer while the
		// GPU could still read them. Its range goes back to device memory and uploads.
		if (m_import && !ImportExcludedRange(key.vaddr, key.size)) {
			LOGF("BufferCache: KYTY_MEM_IMPORT guest rewrote 0x%016" PRIx64 "+0x%" PRIx64
			     " under the GPU: back to device memory\n",
			     key.vaddr, key.size);
			DemoteImported(key.vaddr, key.size);
			std::lock_guard lock(st.mutex);
			st.demoted++;
		}
	}
	{
		std::lock_guard lock(st.mutex);
		batch = std::exchange(st.open, std::make_shared<LateRead::Batch>());
		st.seen.clear();
		st.batches++;
		st.sampled     = ++st.batch_index % static_cast<uint64_t>(LateRead::SamplePeriod()) == 0;
		st.open->index = st.batch_index;
	}
	if (batch->entries.empty() && batch->touched.empty()) {
		return;
	}
	m_scheduler.DeferPriorityOperation(
	    [batch = std::move(batch), sealed = LateRead::NowNs()] { LateRead::Check(batch, sealed); });
}

// runtimeLinker.cpp, unhandled guest fault (diagnostic, with KYTY_MEM_IMPORT_LOG only).
void DescribeImportFault(const uint64_t* values, size_t count) {
	if (!ImportLogEnabled()) {
		return;
	}
	if (auto* cache = g_import_cache.load(std::memory_order_acquire); cache != nullptr) {
		cache->DescribeFault(values, count);
	}
}

void BufferCache::DescribeFault(const uint64_t* values, size_t count) {
	constexpr uint64_t Window = 0x400;
	std::printf("import fault check (+-0x%" PRIx64 " around each value):\n", Window);
	auto& st = LateRead::S();
	for (size_t i = 0; i < count; i++) {
		const auto value = values[i];
		const auto begin = value > Window ? value - Window : 0;
		if (!GuestRange {begin, 2 * Window}.Valid()) {
			continue;
		}
		char       what[2048] = "";
		size_t     used       = 0;
		const auto add        = [&](const char* format, auto... args) {
            if (used < sizeof(what)) {
                const int n = std::snprintf(what + used, sizeof(what) - used, format, args...);
                used        = std::min(sizeof(what), used + static_cast<size_t>(std::max(n, 0)));
            }
		};
		for (auto page = begin & ~(TRACKER_PAGE_SIZE - 1); page < begin + 2 * Window; page += TRACKER_PAGE_SIZE) {
			const auto* owner = m_page_table.Find(page >> PageTable::kPageBits);
			if (owner != nullptr && *owner) {
				const auto& buffer = m_slot_buffers[*owner];
				add(" buffer 0x%" PRIx64 "+0x%" PRIx64 "%s", buffer.CpuAddress(), buffer.Size(),
				                       buffer.IsImported() ? " imported" : " device");
				break;
			}
		}
		if (m_memory_tracker.IsRegionGpuModified(begin, 2 * Window)) {
			add("%s", " gpu-dirty");
		}
		std::vector<std::pair<uint64_t, uint32_t>> labels;
		EopAtGpu::PendingRanges(begin, 2 * Window, labels);
		for (const auto& [base, bytes]: labels) {
			add(" pending-label 0x%" PRIx64 "+%u", base, bytes);
		}
		if (m_owned_mutex.try_lock()) {
			for (const auto& w: m_owned_writes) {
				if (w.vaddr < begin + 2 * Window && begin < w.vaddr + w.bytes.size() && !m_scheduler.IsFree(w.tick)) {
					add(" pending-write-data 0x%" PRIx64 "+%zu", w.vaddr, w.bytes.size());
				}
			}
			m_owned_mutex.unlock();
		}
		if (st.log_mutex.try_lock()) {
			int shown = 0;
			for (auto it = st.log.rbegin(); it != st.log.rend() && shown < 4; ++it) {
				if (it->vaddr < begin + 2 * Window && begin < it->vaddr + it->size) {
					add(" logged-%s-write 0x%" PRIx64 "+0x%" PRIx64 " (%" PRIu64 " ago)",
					                       it->cp ? "cp" : "backing", it->vaddr, it->size,
					                       st.seq.load(std::memory_order_relaxed) - it->seq);
					shown++;
				}
			}
			st.log_mutex.unlock();
		}
		std::printf("  0x%016" PRIx64 ":%s\n", value, used == 0 ? " nothing" : what);
	}
	std::fflush(stdout);
}

void BufferCache::ReadFaultMemory(uint64_t vaddr) {
	if (!GuestGpu::IsGpuThread() && CommandScheduler::InDeferredOperation()) {
		ReadMemory(vaddr, 1);
		return;
	}
	PublishFaultWindow(vaddr, false);
}

void BufferCache::InvalidateFaultMemory(uint64_t vaddr) {
	const bool gpu_thread = GuestGpu::IsGpuThread();
	if (!gpu_thread && CommandScheduler::InDeferredOperation()) {
		InvalidateMemory(vaddr, 1);
		return;
	}
	if (!gpu_thread) {
		LateRead::DelayWriteFault();
	}
	if (!GuestRange {vaddr, 1}.Valid()) {
		EXIT("BufferCache: invalid memory-invalidation range\n");
	}
	if (MemTrackProf::Enabled() && MemTrackProf::InFault() && m_memory_tracker.IsPageWatched(vaddr)) {
		MemTrackProf::NoteBufferHit();
	}
	bool flushed = false;
	// Queued before the page turns writable: another thread then writes it without a fault, and a shader
	// it submits next, reading the bytes by address, must find the page queued.
	m_memory_tracker.InvalidateRegion(
	    vaddr, 1,
	    [this, vaddr, &flushed] {
		    flushed = true;
		    PublishFaultWindow(vaddr, true);
	    },
	    [this, vaddr] { QueueBdaSync(vaddr, 1); });
	if (flushed) {
		QueueBdaSync(vaddr, 1);
		MemTrackProf::Add(MemTrackProf::Counter::WriteFlushCount, 1);
	}
	// KYTY_WRITE_FAULT_READAHEAD=N (pages, default 15; 0 disables): a guest thread that write-
	// faults on the page after its previous write fault (a sequential writer, e.g. a constant
	// ring) also gets the next N CPU-clean pages unprotected and marked CPU-modified, up to the
	// first GPU-modified page. Writes that reach them before the next synchronization do not
	// fault, and the run is unprotected and re-protected with one call each.
	static const uint64_t readahead = [] {
		const char* value = std::getenv("KYTY_WRITE_FAULT_READAHEAD");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : 15ull;
	}();
	if (readahead == 0 || gpu_thread || flushed) {
		return;
	}
	static thread_local uint64_t last_page  = 0;
	static thread_local uint64_t next_page  = 0;
	const auto                   page       = vaddr / TRACKER_PAGE_SIZE;
	const bool                   sequential = page == last_page + 1 || page == next_page;
	last_page                               = page;
	if (!sequential) {
		return;
	}
	const auto marked = m_memory_tracker.ExtendCpuModified(
	    (page + 1) * TRACKER_PAGE_SIZE, readahead * TRACKER_PAGE_SIZE,
	    [&](uint64_t bytes) { QueueBdaSync((page + 1) * TRACKER_PAGE_SIZE, bytes); });
	if (marked != 0) {
		MemTrackProf::Add(MemTrackProf::Counter::ReadAheadPages, marked / TRACKER_PAGE_SIZE);
	}
	next_page         = page + 1 + marked / TRACKER_PAGE_SIZE;
}

void BufferCache::PublishFaultWindow(uint64_t vaddr, bool is_write) {
	if (!GuestGpu::IsGpuThread() && AsyncFaultReadbacks()) {
		// The GPU thread only records and submits the copy; this thread waits for the
		// publication, so other GPU work is not stalled behind the readback.
		std::shared_ptr<ReadbackCompletion> wait_for;
		bool                                own_side    = false;
		uint64_t                            import_wait = 0;
		const auto                          send_start = MemTrackProf::Enabled() ? MemTrackProf::NowNs() : 0;
		const auto                          publish    = [&] {
		m_scheduler.Context().GetGpu().SendCommandSync([this, vaddr, is_write, &wait_for,
		                                                &own_side, &import_wait] {
			MemTrackProf::Timer timer(MemTrackProf::Counter::FaultCmdNs, MemTrackProf::Counter::FaultCmdCount);
			EagerNoteRead(vaddr, 1);
			if (is_write && !IsRegionRegistered(vaddr, 1)) {
				// Cache buffers cover whole tracker pages, so this page has nothing to download.
				{
					std::lock_guard ranges_lock(m_gpu_ranges_mutex);
					m_gpu_modified_ranges.Subtract(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE),
					                               TRACKER_PAGE_SIZE);
				}
				m_memory_tracker.ReleaseUnownedRegion(vaddr, 1);
				QueueBdaSync(vaddr, 1);
				return;
			}
			auto&      buffer = m_slot_buffers[FindBuffer(vaddr, 1)];
			const auto base   = buffer.CpuAddress();
			const auto window = ReadbackWindowBytes();
			const auto begin  = std::max(base, Common::AlignDown(vaddr, window));
			const auto last   = std::min(base + buffer.Size(), Common::AlignDown(vaddr, window) + window);
			if (begin >= last) {
				return;
			}
			// A readback of the same window is already queued: wait for it instead.
			if ((wait_for = FindPendingPublish(begin, last - begin)) != nullptr) {
				return;
			}
			if (buffer.IsImported()) {
				// KYTY_MEM_IMPORT: no copy, the bytes are in guest memory once the writers
				// completed. When they have not, this thread waits for them itself and retries.
				(void)PublishImported(begin, last - begin, false, &import_wait);
				return;
			}
			// Every GPU write to the window already completed: the readback queue copies it
			// at once instead of behind the work queued on the main queue.
			const bool side_ok = m_readback_queue != nullptr && WritesComplete(begin, last - begin);
			const auto backlog = side_ok ? MainQueueBacklog() : 0;
			wait_for           = DownloadForFault(buffer, begin, last - begin, side_ok);
			own_side           = wait_for != nullptr && wait_for->side_tick != 0;
			if (own_side && backlog == 0) {
				// Keep the GPU fed: submit the command buffer being recorded, as the main-queue
				// copy path does.
				m_scheduler.Flush();
			}
			if (wait_for == nullptr) {
				// No GPU-written byte left in the window: nothing to publish.
				m_memory_tracker.UnmarkRegionAsGpuModified(begin, last - begin);
			}
		},LibKernel::Memory::CommandOriginGuest::FaultWindowAsync);
		};
		publish();
		while (import_wait != 0) {
			// The writer was submitted by the command: no lock is held while waiting for it.
			g_import_stats.replayed.fetch_add(1, std::memory_order_relaxed);
			m_scheduler.GetMasterSemaphore().Wait(std::exchange(import_wait, 0));
			publish();
		}
		const auto wait_start = send_start != 0 ? MemTrackProf::NowNs() : 0;
		if (send_start != 0) {
			MemTrackProf::Add(MemTrackProf::Counter::FaultSendNs, wait_start - send_start);
		}
		if (own_side) {
			// Copied on the readback queue: this thread publishes once the copy completed.
			m_readback_queue->Wait(wait_for->side_tick);
			wait_for->side_publish();
		} else if (wait_for != nullptr) {
			wait_for->Wait();
		}
		if (wait_start != 0 && wait_for != nullptr) {
			MemTrackProf::NoteFaultWait(MemTrackProf::NowNs() - wait_start);
		}
		// A write retries against the now write-protected page and takes the CPU-dirty path.
		return;
	}
	const auto send_start = MemTrackProf::Enabled() ? MemTrackProf::NowNs() : 0;
	m_scheduler.Context().GetGpu().SendCommandSync([this, vaddr, is_write] {
		MemTrackProf::Timer timer(MemTrackProf::Counter::FaultCmdNs, MemTrackProf::Counter::FaultCmdCount);
		EagerNoteRead(vaddr, 1);
		if (is_write && !IsRegionRegistered(vaddr, 1)) {
			// Cache buffers cover whole tracker pages, so this page has nothing to download.
			{
				std::lock_guard ranges_lock(m_gpu_ranges_mutex);
				m_gpu_modified_ranges.Subtract(Common::AlignDown(vaddr, TRACKER_PAGE_SIZE),
				                               TRACKER_PAGE_SIZE);
			}
			m_memory_tracker.ReleaseUnownedRegion(vaddr, 1);
			QueueBdaSync(vaddr, 1);
			return;
		}
		auto&      buffer = m_slot_buffers[FindBuffer(vaddr, 1)];
		const auto base   = buffer.CpuAddress();
		// Each fault costs a queue flush and a full timeline wait, and guests walk GPU-written
		// ranges page by page. Publish the GPU-modified bytes of the whole aligned window at
		// once: the neighbouring pages become clean (still write-tracked), so later accesses
		// to them no longer need the GPU. Only the faulting page becomes CPU-modified.
		const auto window = ReadbackWindowBytes();
		const auto begin  = std::max(base, Common::AlignDown(vaddr, window));
		const auto last   = std::min(base + buffer.Size(), Common::AlignDown(vaddr, window) + window);
		// A fault of the GPU thread itself (e.g. indirect arguments read by the command processor)
		// can use the readback queue like ReadMemoryWindow (KYTY_SYNC_SIDE_READS).
		if (begin < last && GuestGpu::IsGpuThread() && ReadWindowOnSideQueue(buffer, begin, last - begin)) {
			// Published (or nothing GPU-written was left in the window).
		} else if (begin < last && DownloadBufferMemory<false>(buffer, begin, last - begin)) {
			m_memory_tracker.UnmarkRegionAsGpuModified(begin, last - begin);
		}
		if (is_write) {
			m_memory_tracker.MarkRegionAsCpuModified(vaddr, 1);
			QueueBdaSync(vaddr, 1);
		}
	},LibKernel::Memory::CommandOriginGuest::FaultWindowSync);
	if (send_start != 0) {
		MemTrackProf::Add(MemTrackProf::Counter::FaultSendNs, MemTrackProf::NowNs() - send_start);
	}
}

// KYTY_MEM_IMPORT_OWNED_READS=0|1|2 (default 2): CPU reads of imported bytes that a command-processor
// WRITE_DATA put in the command stream (WriteGpuOwned) still running on the GPU. 0: read the old bytes
// (device lost seen on one title: the walker binds the previous frame's descriptors); 1: the bytes
// count as GPU-dirty, readers wait for the GPU; 2: readers see the written bytes (OverlayOwnedWrites).
static uint32_t ImportOwnedReads() {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_MEM_IMPORT_OWNED_READS");
		return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 2u;
	}();
	return mode;
}

void BufferCache::OverlayOwnedWrites(uint64_t vaddr, void* data, uint64_t size) {
	if (m_owned_count.load(std::memory_order_acquire) == 0) {
		return;
	}
	std::lock_guard lock(m_owned_mutex);
	std::erase_if(m_owned_writes, [this](const OwnedWrite& w) { return m_scheduler.IsFree(w.tick); });
	m_owned_count.store(m_owned_writes.size(), std::memory_order_release);
	auto* out = static_cast<uint8_t*>(data);
	for (const auto& w: m_owned_writes) {
		const auto begin = std::max(vaddr, w.vaddr);
		const auto end   = std::min(vaddr + size, w.vaddr + w.bytes.size());
		if (begin < end) {
			std::memcpy(out + (begin - vaddr), w.bytes.data() + (begin - w.vaddr), end - begin);
		}
	}
}

bool BufferCache::WriteGpuOwned(uint64_t vaddr, const void* data, uint64_t size) {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_GPU_OWNED_WRITE_DATA");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}));
	if (!enabled || size == 0 || !GuestGpu::IsGpuThread() || !GuestRange {vaddr, size}.Valid() ||
	    m_scheduler.Current().IsInvalid() || !m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return false;
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner == nullptr || !*owner) {
		return false;
	}
	auto& buffer = m_slot_buffers[*owner];
	if (!buffer.IsInBounds(vaddr, size)) {
		return false;
	}
	// A fault readback of these bytes either completes first (they are published and not
	// GPU-owned any more) or has not been recorded yet and copies the buffer with this write.
	WaitPendingPublishes(vaddr, size);
	if (!m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		return false;
	}
	LateRead::NoteBackingWrite(vaddr, size, true); // a command-processor write (before and after)
	NoteTouch(vaddr, size);
	if (buffer.IsImported()) {
		// The buffer is the guest memory: the bytes land there at this point of the stream, and
		// guest readers wait for it (PublishImported).
		WriteDataBuffer(buffer, vaddr, data, size);
		NoteBufferWrite(vaddr, size);
		g_import_stats.owned_labels.fetch_add(1, std::memory_order_relaxed);
		// Copy mode also writes the backing now; here it holds the bytes only once the GPU ran the write, so
		// CPU readers of this point of the stream (the SRT walker resolving descriptors) see the old bytes.
		if (const auto mode = ImportOwnedReads(); mode == 1) {
			std::lock_guard ranges_lock(m_gpu_ranges_mutex);
			m_gpu_modified_ranges.Add(vaddr, size); // readers wait for the GPU (PublishImported)
		} else if (mode == 2) {
			const auto*     bytes = static_cast<const uint8_t*>(data);
			std::lock_guard lock(m_owned_mutex);
			std::erase_if(m_owned_writes, [this](const OwnedWrite& w) { return m_scheduler.IsFree(w.tick); });
			m_owned_writes.push_back({vaddr, m_scheduler.CurrentTick(), {bytes, bytes + size}});
			m_owned_count.store(m_owned_writes.size(), std::memory_order_release);
		}
		return true;
	}
	const bool written = Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size);
	LateRead::NoteBackingWrite(vaddr, size, true);
	if (!written) {
		return false;
	}
	// The pages stay GPU-modified: a later readback copies the cached buffer, which then holds
	// these bytes in command-stream order with the GPU writes around them.
	WriteDataBuffer(buffer, vaddr, data, size);
	NoteBufferWrite(vaddr, size);
	if (EagerReadback::Mode() == 2) [[unlikely]] {
		EagerReadback::Forget(vaddr, size);
	}
	return true;
}



bool BufferCache::InvalidateCompletedWrite(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	bool gpu_owned = false;
	m_memory_tracker.InvalidateRegion(
	    vaddr, size, [&gpu_owned] { gpu_owned = true; }, [this, vaddr, size] { QueueBdaSync(vaddr, size); });
	if (gpu_owned) {
		return false;
	}
	QueueBdaSync(vaddr, size);
	return true;
}

void BufferCache::ReadMemoryWindow(uint64_t vaddr, uint64_t size) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_BACKING_READ_WINDOW");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}();
	if (!enabled || !GuestGpu::IsGpuThread()) {
		ReadMemory(vaddr, size);
		return;
	}
	EagerNoteRead(vaddr, size);
	auto&      buffer = m_slot_buffers[FindBuffer(vaddr, size)];
	const auto base   = buffer.CpuAddress();
	const auto window = ReadbackWindowBytes();
	const auto begin  = std::max(base, Common::AlignDown(vaddr, window));
	const auto last   = std::min(base + buffer.Size(), Common::AlignUp(vaddr + size, window));
	if (begin < last && ReadWindowOnSideQueue(buffer, begin, last - begin, vaddr, size)) {
		return;
	}
	if (begin < last && DownloadBufferMemory<false>(buffer, begin, last - begin)) {
		m_memory_tracker.UnmarkRegionAsGpuModified(begin, last - begin);
	}
}

void BufferCache::RecordGuestComputeDownload(uint64_t address,uint64_t size,Buffer& result,const char* cpu_access) {
 const auto* id=m_page_table.Find(address>>PageTable::kPageBits);
 if(!id || !*id || !m_slot_buffers[*id].IsInBounds(address,size)) throw std::runtime_error("GUEST_COMPUTE_REFUSED buffer_readback_missing");
 auto& source=m_slot_buffers[*id];
 result.CopyFrom(m_scheduler.Current(),source,source.Offset(address),0,size);
 NoteTouch(address,size);
 vk::BufferMemoryBarrier barrier{};barrier.srcAccessMask=vk::AccessFlagBits::eTransferWrite;barrier.dstAccessMask=vk::AccessFlagBits::eHostRead;barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.buffer=result.Handle();barrier.size=size;
 m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&barrier,0,nullptr);
}
void BufferCache::DownloadGuestCompute(uint64_t address,uint64_t size,uint64_t publish_address,LibKernel::Memory::DirectGpuResourceBatch& owner) {
 using namespace LibKernel::Memory;
 Buffer result(m_graphics,m_scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst,size);
 const auto retire=[&](void*) { if(owner.WaitGpuRetired()!=DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=local_buffer_readback_fence\n"); };
 std::unique_ptr<void,decltype(retire)> completion(&owner,retire);
 RecordGuestComputeDownload(address,size,result,owner.ReadbackCpuAccess(publish_address,size));
 completion.reset();
 result.Invalidate(0,size);
 if(owner.PublishRetiredBacking(publish_address,result.Mapped().first(size))!=DirectCpuStatus::Ready) throw std::runtime_error("GUEST_COMPUTE_REFUSED buffer_publication");
}
GuestRange BufferCache::PlanGuestComputeFootprint(uint64_t address,uint64_t size) {
 if(!GuestRange{address,size}.Valid()) return {};
 const auto begin=Common::AlignDown(address,CACHING_PAGESIZE),end=Common::AlignUp(address+size,CACHING_PAGESIZE);
 const auto overlap=ResolveOverlaps(begin,end-begin,true);return {overlap.begin,overlap.end-overlap.begin};
}
bool BufferCache::GuestComputeClean(uint64_t address,uint64_t size,const LibKernel::Memory::DirectGpuResourceBatch& owner) {
 using namespace LibKernel::Memory;
 const auto refuse=[&](const char* site,uint64_t conflict=0,uint64_t conflict_size=0) {
  GpuCodeRefuse(site,"address,size,conflict,conflict_size",{address,size,conflict,conflict_size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  return false;
 };
 if(HasGpuDirtyBytes(address,size) || IsRegionGpuModified(address,size)) return refuse("compute.scope.buffer_dirty");
 const bool pm4_write=owner.Requests().size()==1 && owner.Requests().front().pm4_write.size;
 for(const auto& [base,id]:m_buffers) {
  const auto& buffer=m_slot_buffers[id];
  if(base>=address+size || address>=base+buffer.Size()) continue;
  const bool covered=pm4_write ? base>=address && base+buffer.Size()<=address+size : owner.CanonicalAddress(base,buffer.Size())!=0;
  if(!covered) return refuse("compute.scope.buffer_outside_owner",base,buffer.Size());
 }
 std::unique_lock pending(m_pending_mutex,std::try_to_lock);
 if(!pending.owns_lock()) return refuse("compute.scope.buffer_publish_lock");
 for(const auto& publish:m_pending_publishes) {
  if(publish.begin<address+size && address<publish.end) return refuse("compute.scope.buffer_publish_pending",publish.begin,publish.end-publish.begin);
 }
 return true;
}
Buffer* BufferCache::StageGuestPm4Read(uint64_t address,uint64_t size,uint64_t offset) {
 const auto owner=m_scheduler.Context().GuestComputeOwner();
 if(!owner || !owner->StagesPm4Read(address,size) || !owner->ContainsReadOnlyBacking(address,size) || offset>UINT64_MAX-size) return nullptr;
 auto buffer=std::make_unique<Buffer>(m_graphics,m_scheduler,MemoryUsage::Upload,0,AllFlags,size+offset);
 if(buffer->Mapped().size()<size+offset ||
    owner->CopyBacking(address,buffer->Mapped().subspan(offset,size))!=LibKernel::Memory::DirectCpuStatus::Ready) return nullptr;
 buffer->Flush(offset,size);
 m_guest_compute_read_buffers.push_back(std::move(buffer));
 return m_guest_compute_read_buffers.back().get();
}
Buffer* BufferCache::ImportGuestComputeRead(uint64_t address,uint64_t size,bool draw_image_source) {
 if(!m_guest_compute_read_import || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() ||
    PageManager::DeferringProtect() || EopAtGpu::Enabled() || LateRead::Enabled() || GpuCapture::Enabled() ||
    (m_scheduler.Context().HasGuestDrawTargets() && !draw_image_source)) return nullptr;
 // Canonical publications bypass guest watches. CP image downloads run at a frame boundary
 // or a writeback packet, so exclude older callbacks and the independent readback queue.
 if(m_readback_queue || m_eager || !CpPipeline::BackIdle() || !m_scheduler.NoPrivateCallbacksGuest()) return nullptr;
 const auto owner=m_scheduler.Context().GuestComputeOwner();
 const auto base=Common::AlignDown(address,uint64_t{TRACKER_PAGE_SIZE});
 const auto prefix=address-base;
 if(!size || size>UINT64_MAX-prefix) return nullptr;
 const auto bytes=prefix+size;
 const auto host=owner ? owner->ReadOnlyHostBacking(base,bytes) : 0;
 if(!host) return nullptr;
 const auto flags=vk::BufferUsageFlagBits::eStorageBuffer|vk::BufferUsageFlagBits::eTransferSrc;
 const auto imported=m_guest_compute_read_import->Acquire(host,bytes,flags);
 if(!imported) return nullptr;
 auto buffer=std::make_unique<Buffer>(m_graphics,m_scheduler,base,flags,bytes,*imported,false);
 if(!buffer->IsImported()) return nullptr;
 // Binding can submit unrelated uploads before the dispatch records its use of this handle.
 // Retain it until the scope's fence, not the tick on which the descriptor was prepared.
 m_guest_compute_read_buffers.push_back(std::move(buffer));
 return m_guest_compute_read_buffers.back().get();
}
bool BufferCache::InPlaceReadsOverlap(uint64_t address,uint64_t size) {
 const auto overlaps=[&](const Buffer& buffer) { return buffer.CpuAddress()<address+size && address<buffer.CpuAddress()+buffer.Size(); };
 return std::ranges::any_of(m_guest_compute_read_buffers,[&](const auto& buffer) { return overlaps(*buffer); });
}
void BufferCache::NoteGpuWriteRefusal(uint32_t gate,uint64_t vaddr,uint64_t size) {
 static constexpr const char* names[]={"writer","late_read","capture","readback","importer","page_word","publish","shape","backing","import","write_failed"};
 static std::atomic<uint32_t> seen{0};
 if(gate>=std::size(names)) return;
 PerfStats::Add(PerfStats::Counter(uint32_t(PerfStats::Counter::X86GpuWriteRefuseWriter)+gate),1);
 if((seen.fetch_or(1u<<gate,std::memory_order_relaxed)&(1u<<gate))==0)
  std::fprintf(stderr,"X86_GPUWRITE_REFUSED gate=%s address=%llx size=%llx\n",names[gate],static_cast<unsigned long long>(vaddr),static_cast<unsigned long long>(size));
}
BufferId BufferCache::FindBuffer(uint64_t vaddr, uint64_t size) {
	GpuCapture::Touch(vaddr, size);
	if (vaddr == 0) {
		return NULL_BUFFER_ID;
	}
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid buffer discovery request\n");
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			return *owner;
		}
	}
	return CreateBuffer(vaddr, size);
}

void BufferCache::FindBdaBuffer(uint64_t vaddr, uint64_t size) {
	// shortcut: a buffer a bind created and only BDA reads afterwards can still be collected
	// once (one zero-read frame, one fault) before this marks it; track BDA reads on the GPU if a
	// title shows it.
	if (const auto id = FindBuffer(vaddr, size)) {
		m_slot_buffers[id].bda_read = true;
	}
}

uint64_t BufferCache::MaxRequestSize() const noexcept {
	const auto reserve = 2 * (CACHING_PAGESIZE + STREAM_LEAP_SIZE);
	return m_graphics.max_buffer_size > reserve ? m_graphics.max_buffer_size - reserve : 0;
}

uint64_t BufferCache::FitWindow(uint64_t vaddr, uint64_t size) {
	const auto limit = MaxRequestSize();
	if (size <= limit) {
		return size;
	}
	auto begin       = vaddr;
	auto covered_end = vaddr;
	auto end         = vaddr + limit;
	for (auto it = FirstOverlap(vaddr); it != m_buffers.end() && it->first < end; ++it) {
		const auto& buffer       = m_slot_buffers[it->second];
		const auto  buffer_end   = buffer.CpuAddress() + buffer.Size();
		const auto  merged_begin = std::min(begin, buffer.CpuAddress());
		if (std::max(covered_end, buffer_end) - merged_begin > limit) {
			// Stop before a buffer that cannot be taken in, or at the end of the one holding vaddr.
			end = it->first > vaddr ? it->first : std::min(end, buffer_end);
			break;
		}
		begin       = merged_begin;
		covered_end = std::max(covered_end, buffer_end);
	}
	return std::min(end, begin + limit) - vaddr;
}

BufferCache::BufferMap::iterator BufferCache::FirstOverlap(uint64_t address) {
	auto first = m_buffers.lower_bound(address);
	if (first != m_buffers.begin()) {
		const auto  previous = std::prev(first);
		const auto& buffer   = m_slot_buffers[previous->second];
		if (buffer.CpuAddress() + buffer.Size() > address) {
			first = previous;
		}
	}
	return first;
}

BufferCache::OverlapResult BufferCache::ResolveOverlaps(uint64_t vaddr, uint64_t size,
                                                        bool allow_stream_leap) {
	static constexpr int StreamLeapThreshold = 16;

	auto begin           = vaddr;
	auto end             = vaddr + size;
	auto first           = FirstOverlap(begin);
	auto last            = first;
	int  stream_score    = 0;
	bool has_stream_leap = false;
	for (; last != m_buffers.end() && last->first < end; ++last) {
		const auto& buffer        = m_slot_buffers[last->second];
		const auto  buffer_begin  = buffer.CpuAddress();
		const auto  buffer_end    = buffer_begin + buffer.Size();
		const bool  expands_left  = buffer_begin < begin;
		const bool  expands_right = buffer_end > end;
		begin                     = std::min(begin, buffer_begin);
		end                       = std::max(end, buffer_end);
		if (allow_stream_leap && !has_stream_leap &&
		    (stream_score += buffer.StreamScore()) > StreamLeapThreshold) {
			has_stream_leap = true;
			// Reserve space in the incoming stream's direction of growth.
			// The old buffer extending left of the request predicts growth to the right, and vice
			// versa.
			// KYTY_MEM_IMPORT: a leap stays inside the run of direct memory the range is mapped from,
			// or the buffer could not use the guest's memory; it shrinks (halving) until it fits.
			// KYTY_MEM_IMPORT=2 only: imported rings are read live by work recorded earlier (device
			// lost observed); with 1 the leaped stream buffers stay in device memory.
			static const bool import_leaps = [] {
				const char* value = std::getenv("KYTY_MEM_IMPORT");
				return value != nullptr && std::strtol(value, nullptr, 10) == 2;
			}();
			const bool clamp_leap = m_import != nullptr && import_leaps &&
			                        LibKernel::Memory::BackingHostAddress(begin, end - begin) != 0;
			const auto fitting_leap = [&](uint64_t leap, bool right) {
				if (!clamp_leap) {
					return leap;
				}
				for (; leap >= TRACKER_PAGE_SIZE; leap /= 2) {
					if (LibKernel::Memory::BackingHostAddress(right ? begin - leap : begin,
					                                          end - begin + leap) != 0) {
						return leap;
					}
				}
				return uint64_t {0};
			};
			if (expands_left) {
				end += fitting_leap(std::min(STREAM_LEAP_SIZE, (vaddr < LOWER_ADDRESS_SIZE ? LOWER_ADDRESS_SIZE
				                                               : LibKernel::Memory::kExtendedMemoryBase +
				                                                     LibKernel::Memory::kExtendedMemorySize) -
				                                                  end),
				                    false);
			}
			if (expands_right) {
				const auto minimum = vaddr < LOWER_ADDRESS_SIZE
				                         ? CACHING_PAGESIZE * 2
				                         : LibKernel::Memory::kExtendedMemoryBase;
				if (begin > minimum) {
					begin -= fitting_leap(std::min(STREAM_LEAP_SIZE, begin - minimum), true);
				}
				first = FirstOverlap(begin);
				begin = std::min(begin, first->first);
			}
		}
	}
	return {first, last, begin, end, has_stream_leap};
}

void BufferCache::JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score) {
	auto& new_buffer = m_slot_buffers[new_id];
	auto& overlap    = m_slot_buffers[overlap_id];
	if (accumulate_stream_score) {
		new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
	}
	if (!new_buffer.IsImported()) {
		new_buffer.CopyFrom(m_scheduler.Current(), overlap, 0,
		                    overlap.CpuAddress() - new_buffer.CpuAddress(), overlap.Size());
		// The copy moves the old buffer's GPU-written bytes into the new one, recorded now.
		if (overlap.IsImported() && LateRead::Watch() != 0) {
			// The copy reads guest memory at GPU execution, unwatched: the pages the watch cleaned
			// upload from a snapshot again, as without the watch.
			for (auto page = overlap.CpuAddress(); page < overlap.CpuAddress() + overlap.Size(); page += TRACKER_PAGE_SIZE) {
				if (!m_memory_tracker.IsRegionGpuModified(page, TRACKER_PAGE_SIZE)) {
					m_memory_tracker.MarkRegionAsCpuModified(page, TRACKER_PAGE_SIZE);
				}
			}
		}
	} else if (!overlap.IsImported()) {
		// The new buffer is guest memory: only the GPU-written bytes of the old one are newer (the
		// rest is already there, or older than the guest's own writes).
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
		{
			std::lock_guard ranges_lock(m_gpu_ranges_mutex);
			m_gpu_modified_ranges.ForEachInRange(overlap.CpuAddress(), overlap.Size(),
			                                     [&](uint64_t start, uint64_t end) {
				                                     ranges.emplace_back(start, end);
			                                     });
		}
		for (const auto& [start, end]: ranges) {
			new_buffer.CopyFrom(m_scheduler.Current(), overlap, start - overlap.CpuAddress(),
			                    start - new_buffer.CpuAddress(), end - start);
		}
		g_import_stats.join_copies.fetch_add(ranges.size(), std::memory_order_relaxed);
	}
	NoteTouch(overlap.CpuAddress(), overlap.Size()); // read from the old buffer, written to the new one
	DeleteBuffer(overlap_id);
}

// KYTY_MEM_IMPORT_EXCLUDE=begin-end[,begin-end...] (hex guest addresses, diagnostic): buffers
// touching these ranges stay in device memory.
static bool ImportExcluded(uint64_t vaddr, uint64_t size) {
	static const std::vector<std::pair<uint64_t, uint64_t>> ranges = [] {
		std::vector<std::pair<uint64_t, uint64_t>> out;
		const char* value = std::getenv("KYTY_MEM_IMPORT_EXCLUDE");
		for (const char* at = value; at != nullptr && *at != '\0';) {
			char*      next  = nullptr;
			const auto begin = std::strtoull(at, &next, 16);
			if (next == at || *next != '-') {
				break;
			}
			at             = next + 1;
			const auto end = std::strtoull(at, &next, 16);
			if (next == at) {
				break;
			}
			out.emplace_back(begin, end);
			at = *next == ',' ? next + 1 : next;
		}
		return out;
	}();
	return std::any_of(ranges.begin(), ranges.end(),
	                   [&](const auto& r) { return vaddr < r.second && r.first < vaddr + size; });
}

void BufferCache::DemoteImported(uint64_t vaddr, uint64_t size) {
	m_import_demoted.emplace_back(vaddr, vaddr + size);
	DropImported(vaddr, size);
	// The key may be stale: a device buffer now holds the range, some pages GPU-written since.
	m_memory_tracker.MarkRegionAsCpuModifiedExceptGpu(vaddr, size);
}

// KYTY_MEM_IMPORT_GPU_WRITES=1 keeps GPU-written buffers on imported memory (device lost seen on one
// title: a compute shader then never completes); by default they go back to device memory at their first
// write binding, and only buffers the GPU reads use guest memory.
static bool ImportGpuWrites() {
	static const bool keep = [] {
		const char* value = std::getenv("KYTY_MEM_IMPORT_GPU_WRITES");
		return value != nullptr && std::strcmp(value, "0") != 0;
	}();
	return keep;
}

// KYTY_MEM_IMPORT_SHADERS=addr[,addr...] (hex guest shader addresses, local configuration): the
// buffers these compute shaders bind, read or written, leave imported memory for good.
void BufferCache::BeginImportShader(uint64_t cs_address) {
	static const std::vector<uint64_t> shaders = [] {
		std::vector<uint64_t> out;
		const char*           value = std::getenv("KYTY_MEM_IMPORT_SHADERS");
		for (const char* at = value; at != nullptr && *at != '\0';) {
			char*      next    = nullptr;
			const auto address = std::strtoull(at, &next, 16);
			if (next == at) {
				break;
			}
			out.push_back(address);
			at = *next == ',' ? next + 1 : next;
		}
		return out;
	}();
	m_import_shader = m_import && std::find(shaders.begin(), shaders.end(), cs_address) != shaders.end()
	                      ? cs_address
	                      : 0;
}

bool BufferCache::ImportExcludedRange(uint64_t vaddr, uint64_t size) const {
	return ImportExcluded(vaddr, size) ||
	       std::any_of(m_import_demoted.begin(), m_import_demoted.end(),
	                   [&](const auto& r) { return vaddr < r.second && r.first < vaddr + size; });
}

BufferId BufferCache::CreateBuffer(uint64_t vaddr, uint64_t size) {
	EXIT_IF(m_scheduler.Current().IsInvalid());
	const auto end = Common::AlignUp(vaddr + size, CACHING_PAGESIZE);
	vaddr = Common::AlignDown(vaddr, CACHING_PAGESIZE);
	size               = end - vaddr;
	auto overlap = ResolveOverlaps(vaddr, size, true);
	// A stream leap takes in every buffer starting inside it, however far it ends (FitWindow
	// cannot see that): above the device limit, merge without the leap.
	if (overlap.end - overlap.begin > m_graphics.max_buffer_size) {
		overlap = ResolveOverlaps(vaddr, size, false);
	}
 const auto owner=m_scheduler.Context().GuestComputeOwner();
 if(owner && !owner->CanonicalAddress(overlap.begin,overlap.end-overlap.begin)) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=buffer_footprint_expansion");

	const auto flags   = AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress;
	const auto bytes   = overlap.end - overlap.begin;

	// KYTY_MEM_IMPORT: a range mapped from one run of direct memory gets the guest's own bytes.
	std::optional<ImportedMemory> imported;
	uint64_t                      host = 0;
	if (m_import) {
		host = ImportExcludedRange(overlap.begin, bytes) ? 0
		                                                 : LibKernel::Memory::BackingHostAddress(overlap.begin, bytes);
		if (host != 0) {
			imported = m_import->Acquire(host, bytes, flags);
		}
	}
	const auto id =
	    imported ? m_slot_buffers.insert(m_graphics, m_scheduler, overlap.begin, flags, bytes, *imported)
	             : m_slot_buffers.insert(m_graphics, m_scheduler,
	                                     MemoryUsage::DeviceLocal,
	                                     overlap.begin, flags, bytes);
	auto& buffer = m_slot_buffers[id];
	if (!buffer.IsImported()) {
		imported.reset(); // the buffer refused the imported memory: device memory (Buffer)
	}
	if (m_import) {
		(imported ? g_import_stats.imported : host != 0 ? g_import_stats.failed : g_import_stats.device)
		    .fetch_add(1, std::memory_order_relaxed);
		static std::atomic<uint32_t> logged {0};
		if (!imported && logged.fetch_add(1, std::memory_order_relaxed) < 256) {
			LOGF("BufferCache: KYTY_MEM_IMPORT device buffer guest=0x%016" PRIx64 " size=0x%" PRIx64
			     " request=0x%016" PRIx64 "+0x%" PRIx64 " backed=%d leap=%d joined=%d\n",
			     overlap.begin, bytes, vaddr, size,
			     static_cast<int>(LibKernel::Memory::BackingHostAddress(vaddr, size) != 0),
			     static_cast<int>(overlap.has_stream_leap), static_cast<int>(overlap.first != overlap.last));
		}
		if (imported && ImportLogEnabled()) {
			LOGF("BufferCache: KYTY_MEM_IMPORT imported guest=0x%016" PRIx64 " size=0x%" PRIx64 " leap=%d\n",
			     overlap.begin, bytes, static_cast<int>(overlap.has_stream_leap));
		}
	}
	buffer.leaped = overlap.has_stream_leap;
	SetVulkanObjectNameF(m_graphics.device, buffer.Handle(),
	                     "Kyty.GameBuffer{}[guest=0x{:016x} size=0x{:x}]",
	                     buffer.IsImported() ? ".Imported" : "", overlap.begin, bytes);
	if (overlap.first != overlap.last) {
		NoteBufferWrite(overlap.begin, overlap.end - overlap.begin);
	}
	for (auto it = overlap.first; it != overlap.last;) {
		const auto old_id = (it++)->second;
		buffer.leaped |= m_slot_buffers[old_id].leaped;
		buffer.bda_read |= m_slot_buffers[old_id].bda_read;
		JoinOverlap(id, old_id, !overlap.has_stream_leap);
	}
	Register(id);
	return id;
}

// KYTY_UPLOAD_BARRIER_BATCH=0 restores one barrier pair per upload.
static bool UploadBarrierBatchEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_UPLOAD_BARRIER_BATCH");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// KYTY_UPLOAD_BATCH: 1 (default) = the copies of an upload batch are recorded together when the
// batch flushes, one vkCmdCopyBuffer per source and destination pair, between one leading and one
// trailing barrier, and the draw and dispatch resource uploads run in batches; 0 = one copy per
// upload as recorded, batches only around buffer discovery and BDA synchronization.
int BufferCache::UploadBatchMode() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_UPLOAD_BATCH");
		return value == nullptr ? 1 : static_cast<int>(std::strtol(value, nullptr, 10) != 0);
	}));
	return UploadBarrierBatchEnabled() ? mode : 0;
}

void BufferCache::BeginUploadBatch() noexcept {
	if (UploadBarrierBatchEnabled()) {
		m_upload_batch_depth++;
	}
}

void BufferCache::EndUploadBatch() {
	if (!UploadBarrierBatchEnabled()) {
		return;
	}
	EXIT_IF(m_upload_batch_depth == 0);
	if (--m_upload_batch_depth == 0) {
		m_batch_ranges.clear();
		if (m_scheduler.Active() && m_scheduler.Current().UploadPostPending()) {
			m_scheduler.Current().FlushUploadPost();
		}
	}
}

static bool CopyBufferUpload(RenderContext& context, uint64_t address, uint8_t* destination,
                             uint64_t size) noexcept {
	// KYTY_FEX_FIXTURE_ALIAS_READ: admitted by SynchronizeBuffer; the alias only, no resolver (no DirectCpu under the selection).
	if (Common::GuestMemory::AliasReadFixture()) {
		LibKernel::Memory::ReadThroughAlias("upload", address, destination, size);
	} else if (!context.CopyGuestComputeBacking(address, destination, size)) {
		EXIT("BufferCache: failed to read sparse guest buffer memory\n");
	}
	return EopAtGpu::OverlayPending(address, destination, size);
}

void BufferCache::NoteTouch(uint64_t vaddr, uint64_t size) {
	if (UploadHeadEnabled()) {
		m_scheduler.CurrentUnchecked().Touches().Note(vaddr, vaddr + size);
	}
}

Buffer* BufferCache::GetBdaPageTableBuffer() {
	if (UploadHeadEnabled()) {
		m_scheduler.CurrentUnchecked().Touches().NoteAll();
	}
	return &m_bda_pagetable_buffer;
}

// KYTY_AB_FLAG=upload_head: the forced-off arm records in place; the log is kept in both arms.
bool BufferCache::HoistUpload(const Buffer& buffer, vk::Buffer source,
                              std::span<const vk::BufferCopy> copies) {
	if (!UploadHeadEnabled()) {
		return false;
	}
	PerfStats::ScopedTimer timer(PerfStats::Counter::UploadHeadNs);
	auto&                  command = m_scheduler.Current();
	auto&                  touches = command.Touches();
	const auto             base    = buffer.CpuAddress();
	uint64_t               begin   = UINT64_MAX;
	uint64_t               end     = 0;
	uint64_t               bytes   = 0;
	for (const auto& copy: copies) {
		begin = std::min<uint64_t>(begin, copy.dstOffset);
		end   = std::max<uint64_t>(end, copy.dstOffset + copy.size);
		bytes += copy.size;
	}
	// The envelope first: one walk of the log for most uploads.
	auto use = touches.Find(base + begin, base + end);
	if (use == UploadHead::Use::Touched && copies.size() > 1) {
		const bool touched = std::any_of(copies.begin(), copies.end(), [&](const vk::BufferCopy& copy) {
			const auto first = base + copy.dstOffset;
			return touches.Find(first, first + copy.size) != UploadHead::Use::Free;
		});
		use = touched ? UploadHead::Use::Touched : UploadHead::Use::Free;
	}
	for (const auto& copy: copies) {
		touches.Note(base + copy.dstOffset, base + copy.dstOffset + copy.size);
	}
	if (UploadHeadMode() == 2) [[unlikely]] {
		// "seen" shows that the check finds the uses the log knows; "missed" must stay 0.
		const char* command = nullptr;
		for (const auto& copy: copies) {
			if (command == nullptr) {
				command = UploadHead::Check::FindUse(buffer.Handle(), copy.dstOffset, copy.dstOffset + copy.size);
			}
		}
		// Its first byte: only a shader binding covers it (guest page 0 is never mapped, and the initial
		// fill is in the first command buffer, which the check does not follow).
		if (command == nullptr && use != UploadHead::Use::Touched &&
		    UploadHead::Check::FindUse(m_bda_pagetable_buffer.Handle(), 0, 1) != nullptr) {
			command = "address reader";
		}
		if (command != nullptr && use != UploadHead::Use::Free) {
			PerfStats::Add(PerfStats::Counter::UploadHeadSeen, 1);
		} else if (command != nullptr) {
			PerfStats::Add(PerfStats::Counter::UploadHeadMissed, 1);
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
				std::printf("PERF uploadhead missed: 0x%016" PRIx64 "-0x%016" PRIx64 " used by: %s\n", base + begin,
				            base + end, command);
			}
			return false; // in place, where it is right
		}
	}
	if (use != UploadHead::Use::Free) {
		PerfStats::Add(use == UploadHead::Use::Touched ? PerfStats::Counter::UploadHeadTouched
		                                               : PerfStats::Counter::UploadHeadUnknown,
		               1);
		return false;
	}
	if (PerfStats::AbOff("upload_head")) {
		return false;
	}
	command.HoistUploadCopies(source, buffer.Handle(), copies);
	PerfStats::Add(PerfStats::Counter::UploadHeadMoved, 1);
	PerfStats::Add(PerfStats::Counter::UploadHeadCopies, copies.size());
	PerfStats::Add(PerfStats::Counter::UploadHeadBytes, bytes);
	return true;
}

bool BufferCache::SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size, bool is_written,
                                    bool is_texel_buffer, ImageId image) {
	MemTrackProf::Timer prof_timer(MemTrackProf::Counter::SyncNs, MemTrackProf::Counter::SyncCount);
	// KYTY_FEX_FIXTURE_ALIAS_READ: the tracker clears, re-protects and emits whole pages, so their envelope is admitted first,
	// before the imported branch, any re-protection batch and the tracker's first effect.
	if (Common::GuestMemory::AliasReadFixture()) {
		LibKernel::Memory::AdmitAliasPages("upload", vaddr, size, TRACKER_PAGE_SIZE);
	}
	if (buffer.IsImported()) {
		m_sync_other++;
		// The GPU reads the guest's bytes at execution: nothing to upload, no re-protection. A
		// write only takes GPU ownership (CPU readers wait for the writer, see PublishImported).
		const auto tick = m_scheduler.CurrentTick();
		for (auto chunk = vaddr >> 16; chunk <= (vaddr + size - 1) >> 16; chunk++) {
			if (decltype(m_read_ticks)::IsValidPage(chunk)) {
				m_read_ticks[chunk] = tick;
			}
		}
		if (is_written) {
			if (ImportLogEnabled() && g_import_logged_writes.insert(vaddr >> 14u).second) {
				LOGF("BufferCache: KYTY_MEM_IMPORT gpu write guest=0x%016" PRIx64 "+0x%" PRIx64
				     " buffer=0x%016" PRIx64 "+0x%" PRIx64 " texel=%d\n",
				     vaddr, size, buffer.CpuAddress(), buffer.Size(), static_cast<int>(is_texel_buffer));
			}
			m_memory_tracker.ForEachUploadRange(
			    vaddr, size, true, [](uint64_t, uint64_t) noexcept {}, []() noexcept {});
			g_import_stats.write_syncs.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		g_import_stats.read_syncs.fetch_add(1, std::memory_order_relaxed);
		if (is_texel_buffer) {
			NoteBufferWrite(vaddr, size);
			const bool filled = SynchronizeBufferFromImage(buffer, image);
			if (filled) {
				g_import_stats.image_syncs.fetch_add(1, std::memory_order_relaxed);
			}
			return filled;
		}
		return false;
	}
	const bool defer_written = is_written && m_reprotect_batch && GuestGpu::InPacketHandler() && WrittenSyncDefer();
	if (m_reprotect_batch && (!is_written || defer_written)) {
		EnsureReprotectBatch();
	}
	// A read-only synchronization of a range with no CPU-modified page makes no copy and changes no
	// tracker bit (ForEachUploadRange would only lock each region to find that out): most calls.
	// Written ranges must still take GPU ownership; texel buffers still check the image below.
	if (!is_written && !is_texel_buffer && MemoryTracker::SkipCleanReadOnly() &&
	    !m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		return false;
	}
	// Staging more than the ring at once takes a one-time host buffer of that size, which drivers
	// refuse above their allocation limit (2 GiB on AMD): synchronize ring-sized parts instead.
	// Each part records its copies before the next one maps the ring; parts end on tracker pages.
	if (const auto part = Common::AlignDown(m_staging_buffer.Size(), TRACKER_PAGE_SIZE);
	    part != 0 && size > part) {
		const auto end = vaddr + size;
		for (auto begin = vaddr; begin < end;) {
			const auto next = std::min(end, Common::AlignDown(begin + part, TRACKER_PAGE_SIZE));
			(void)SynchronizeBuffer(buffer, begin, next - begin, is_written, false);
			begin = next;
		}
		if (!is_texel_buffer || is_written) {
			return false;
		}
		NoteBufferWrite(vaddr, size);
		const bool filled = SynchronizeBufferFromImage(buffer, image);
		m_sync_other += filled ? 1 : 0;
		return filled;
	}
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	vk::Buffer                  source;
	m_memory_tracker.ForEachUploadRange(
	    vaddr, size, is_written,
	    [&](uint64_t address, uint64_t bytes) noexcept {
		    copies.emplace_back(total_size, buffer.Offset(address), bytes);
		    total_size += bytes;
	    },
	    [&]() noexcept { source = UploadCopies(buffer, copies, total_size, !is_written); }, true,
	    defer_written);
	if (is_written && s_written_defer_hook != nullptr) [[unlikely]] {
		s_written_defer_hook(s_written_defer_hook_context, vaddr, size);
	}
	if (source) {
		m_sync_uploads++;
		NoteBufferWrite(vaddr, size, true);
	}
	if (source && !HoistUpload(buffer, source, copies)) {
		auto& command = m_scheduler.Current();
		const bool batch = m_upload_batch_depth != 0;
		// Evaluated before any handle use: a pending trailing barrier means the previous recorded
		// work is an upload of this batch, whose leading barrier already covers this one.
		bool joined = batch && command.UploadPostPending();
		command.EndRendering();
		const auto native = batch ? command.HandleForUpload() : command.Handle();
		if (!batch) {
			vk::BufferMemoryBarrier before {};
			before.srcAccessMask = vk::AccessFlagBits::eMemoryRead |
			                       vk::AccessFlagBits::eMemoryWrite |
			                       vk::AccessFlagBits::eTransferRead |
			                       vk::AccessFlagBits::eTransferWrite;
			before.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
			before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			before.buffer              = buffer.Handle();
			before.offset              = 0;
			before.size                = buffer.Size();
			native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
			                       vk::PipelineStageFlagBits::eTransfer,
			                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &before, 0,
			                       nullptr);
			native.copyBuffer(source, buffer.Handle(), static_cast<uint32_t>(copies.size()),
			                  copies.data());
			auto after          = before;
			after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
			after.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
			native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
			                       vk::PipelineStageFlagBits::eAllCommands,
			                       vk::DependencyFlagBits::eByRegion, 0, nullptr, 1, &after, 0,
			                       nullptr);
		} else if (UploadBatchMode() != 0) {
			// The copy is recorded with the batch's barriers when the batch flushes.
			command.DeferUploadCopies(source, buffer.Handle(), copies);
		} else {
			// Destination ranges of this batch's copies: a later copy over the same bytes needs an
			// explicit write-after-write dependency (the pending trailing barrier is not one).
			bool overlap = false;
			for (const auto& copy: copies) {
				const uint64_t begin = copy.dstOffset;
				const uint64_t end   = copy.dstOffset + copy.size;
				for (const auto& range: m_batch_ranges) {
					overlap |= range.buffer == buffer.Handle() && begin < range.end &&
					           range.begin < end;
				}
			}
			if (joined && m_batch_ranges.size() > 256) {
				joined = false; // bound the overlap bookkeeping: start a new leading barrier
			}
			if (!joined) {
				m_batch_ranges.clear();
			}
			vk::MemoryBarrier2 shared {};
			if (!joined) {
				// Everything recorded before orders and becomes visible before the batch's copies
				// (global scope: the batch's later copies may target other buffers).
				shared.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
				shared.srcAccessMask =
				    vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
				shared.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
				shared.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
			} else if (overlap) {
				shared.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
				shared.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
				shared.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
				shared.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
			}
			if (!joined || overlap) {
				vk::DependencyInfo dependency {};
				dependency.dependencyFlags    = vk::DependencyFlagBits::eByRegion;
				dependency.memoryBarrierCount = 1;
				dependency.pMemoryBarriers    = &shared;
				native.pipelineBarrier2(dependency);
			}
			native.copyBuffer(source, buffer.Handle(), static_cast<uint32_t>(copies.size()),
			                  copies.data());
			for (const auto& copy: copies) {
				m_batch_ranges.push_back(
				    {buffer.Handle(), copy.dstOffset, copy.dstOffset + copy.size});
			}
			command.DeferUploadPost();
		}
	}
	if (is_texel_buffer && !is_written) {
		// May copy an image into the buffer.
		NoteBufferWrite(vaddr, size);
		const bool filled = SynchronizeBufferFromImage(buffer, image);
		m_sync_other += filled ? 1 : 0;
		return filled;
	}
	return false;
}

static bool ProtectCoalesceEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_PROTECT_COALESCE");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}();
	return enabled;
}

bool BufferCache::ReprotectBatchEnabled() noexcept {
	return Common::GuestMemory::base == 0 && ReprotectBatchMode() != 0;
}

void BufferCache::EnsureReprotectBatch() {
	if (!GuestGpu::IsGpuThread()) {
		return;
	}
	if (!m_deferring_uploads) {
		m_deferring_uploads = true;
		m_scheduler.SetPreSubmit(
		    [](void* context) { static_cast<BufferCache*>(context)->FlushDeferredUploads(); }, this);
	}
	if (!PageManager::DeferringProtect()) {
		PageManager::BeginDeferredProtect();
	}
}

void BufferCache::FlushBatchedUploads() {
	if (m_reprotect_batch && m_deferring_uploads) {
		FlushDeferredUploads();
	}
}

void BufferCache::ReportWrittenDefer(double seconds, uint64_t frames) {
	const auto s = PageManager::TakeWrittenDeferStats();
	if (s.recorded == 0) {
		return;
	}
	// recorded = host calls the immediate path would have made; calls = calls the flushes made.
	const auto f = static_cast<double>(std::max<uint64_t>(frames, 1));
	std::printf("PERF wdefer %.1fs: recorded=%" PRIu64 " calls=%" PRIu64 " saved=%" PRId64 " (per frame %.1f/%.1f)\n",
	            seconds, s.recorded, s.calls, static_cast<int64_t>(s.recorded - s.calls),
	            static_cast<double>(s.recorded) / f, static_cast<double>(s.calls) / f);
}

void BufferCache::FlushWrittenProtect() {
	if (PageManager::WrittenProtectPending()) [[unlikely]] {
		std::lock_guard lock(m_deferred_mutex); // flushes are serialized (FlushDeferredUploads)
		PageManager::FlushWrittenProtect();
	}
}

bool BufferCache::BeginDeferredUploads() {
	// A biased upload must read through its current resource lease.
	if (Common::GuestMemory::base != 0) {
		return false;
	}
	if (m_reprotect_batch) {
		EnsureReprotectBatch();
		return false;
	}
	if (!ProtectCoalesceEnabled() || !m_staging_buffer.IsCoherent() || m_deferring_uploads) {
		return false;
	}
	m_deferring_uploads = true;
	PageManager::BeginDeferredProtect();
	m_scheduler.SetPreSubmit(
	    [](void* context) { static_cast<BufferCache*>(context)->FlushDeferredUploads(); }, this);
	return true;
}

// Order matters: the recorded protections first, then the bytes. A guest write that lands
// before a page's protection is applied is in the copy; a later one faults and is logged.
void BufferCache::FlushDeferredUploads() {
	// One flush at a time: the protections of everything recorded so far, then all their copies.
	std::lock_guard lock(m_deferred_mutex);
	PageManager::FlushDeferredProtect();
	MemTrackProf::Timer prof_timer(MemTrackProf::Counter::UploadCopyNs);
	PerfStats::ScopedTimer timer(PerfStats::Counter::StagingWriteNs);
	for (const auto& copy: m_deferred_copies) {
		PerfStats::Add(PerfStats::Counter::StagingWriteBytes, copy.size);
		PerfStats::Add(PerfStats::Counter::StagingWriteCount, 1);
		if (!m_scheduler.Context().CopyGuestComputeBacking(copy.address, copy.destination, copy.size)) {
			EXIT("BufferCache: failed to read sparse guest buffer memory\n");
		}
		(void)EopAtGpu::OverlayPending(copy.address, copy.destination, copy.size);
	}
	if (ReprotectBatchMode() == 2 && !m_deferred_copies.empty()) [[unlikely]] {
		static uint64_t flushes = 0;
		static uint64_t copies  = 0;
		copies += m_deferred_copies.size();
		if ((++flushes & 0x3fffu) == 0) {
			const auto stats = PageManager::GetDeferredVerifyStats();
			std::printf("BufferCache: KYTY_REPROTECT_BATCH=2 flushes=%" PRIu64 " copies=%" PRIu64
			            " pages_checked=%" PRIu64 " mismatches=%" PRIu64 "\n",
			            flushes, copies, stats.checked, stats.mismatch);
			std::fflush(stdout);
		}
	}
	m_deferred_copies.clear();
}

void BufferCache::EndDeferredUploads() {
	FlushDeferredUploads();
	PageManager::EndDeferredProtect();
	m_scheduler.SetPreSubmit(nullptr, nullptr);
	m_deferring_uploads = false;
}

vk::Buffer BufferCache::UploadCopies(Buffer& buffer, std::span<vk::BufferCopy> copies,
                                     uint64_t total_size, bool may_defer) {
	if (copies.empty()) {
		return nullptr;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferUploadBytes, total_size);
	PerfStats::Add(PerfStats::Counter::BufferSourceUploadBytes, total_size);
	MemTrackProf::Add(MemTrackProf::Counter::UploadBytes, total_size);
	MemTrackProf::Add(MemTrackProf::Counter::UploadCopies, copies.size());
	// Only a thread whose re-protections were deferred defers the copy (its protections are
	// applied by the flush, before the copy).
	if (PageManager::DeferringProtect() && m_deferring_uploads && may_defer) {
		// No wait for ring space here (a wait submits): such uploads take the immediate path.
		const auto [mapped, offset] = m_staging_buffer.Map(total_size, 4, false);
		if (mapped != nullptr) {
			std::lock_guard lock(m_deferred_mutex);
			for (auto& copy: copies) {
				m_deferred_copies.push_back(
				    {buffer.CpuAddress() + copy.dstOffset, mapped + copy.srcOffset, copy.size});
				copy.srcOffset += offset;
			}
			m_staging_buffer.Commit(); // coherent: no flush to order after the copies
			return m_staging_buffer.Handle();
		}
		// Immediate path: everything recorded so far is applied first, in order.
		FlushDeferredUploads();
	}

	const auto source = UploadMemory(m_graphics, m_scheduler, m_staging_buffer, total_size, 4,
	    vk::BufferUsageFlagBits::eTransferSrc, [&](uint8_t* mapped, uint64_t base_offset) {
		MemTrackProf::Timer timer(MemTrackProf::Counter::UploadCopyNs);
		for (auto& copy: copies) {
			const auto address = buffer.CpuAddress() + copy.dstOffset;
			(void)CopyBufferUpload(m_scheduler.Context(), address, mapped + copy.srcOffset, copy.size);
			copy.srcOffset += base_offset;
		}
	});
	return source.first->Handle();
}

// KYTY_STREAM_REUSE: 1 (default, also when unset) = stream copies reused (streamReusePolicy.h),
// 0 = a copy for every use, 2 = reuse with checks: every reuse is compared with a new copy, and a
// difference takes the new copy. Off while the late-read detector runs (it checks each copy).
static int StreamReuseMode() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_STREAM_REUSE");
		const auto  v     = value != nullptr ? std::strtol(value, nullptr, 10) : 1;
		const int   mode  = LateRead::Enabled() ? 0 : v == 0 || v == 2 ? static_cast<int>(v) : 1;
		std::printf("BufferCache: KYTY_STREAM_REUSE=%d (stream copy reuse)\n", mode);
		return mode;
	}));
}

namespace {
struct StreamReuseStats {
	std::atomic<uint64_t> fresh {0};
	std::atomic<uint64_t> fresh_bytes {0};
	std::atomic<uint64_t> hit_bytes {0};
	std::atomic<uint64_t> overlaid {0};
	std::atomic<uint64_t> verified {0};
	std::atomic<uint64_t> diffs {0};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(StreamReuse::Result::Count)> results {};
};
StreamReuseStats g_stream_reuse_stats;
// One writer at a time (the thread that holds the stream path): no locked add needed.
void Bump(std::atomic<uint64_t>& counter, uint64_t n = 1) {
	counter.store(counter.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}
} // namespace

void BufferCache::ReportStreamReuse(double seconds, uint64_t frames) {
	auto&      st   = g_stream_reuse_stats;
	const auto take = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
	std::array<uint64_t, static_cast<size_t>(StreamReuse::Result::Count)> r {};
	for (size_t i = 0; i < r.size(); i++) {
		r[i] = take(st.results[i]);
	}
	const auto fresh = take(st.fresh);
	const auto hits  = r[static_cast<size_t>(StreamReuse::Result::Hit)];
	if (fresh + hits == 0 || seconds <= 0.0) {
		return;
	}
	using R = StreamReuse::Result;
	std::printf("PERF streamreuse %.1fs: mode=%d frames=%" PRIu64 " fresh=%" PRIu64 "(%" PRIu64 "B) hits=%" PRIu64
	            "(%" PRIu64 "B) share=%.1f%% miss empty=%" PRIu64 " packet=%" PRIu64 " store=%" PRIu64
	            " tick=%" PRIu64 " lap=%" PRIu64 " overlaid=%" PRIu64 " verify checked=%" PRIu64 " diffs=%" PRIu64 "\n",
	            seconds, StreamReuseMode(), frames, fresh, take(st.fresh_bytes), hits, take(st.hit_bytes),
	            100.0 * static_cast<double>(hits) / static_cast<double>(fresh + hits),
	            r[static_cast<size_t>(R::Empty)], r[static_cast<size_t>(R::PacketEpoch)],
	            r[static_cast<size_t>(R::StoreEpoch)], r[static_cast<size_t>(R::Tick)], r[static_cast<size_t>(R::Lap)],
	            take(st.overlaid), take(st.verified), take(st.diffs));
}

// KYTY_STREAM_REUSE=2: the earlier copy against a new one (with the pending labels).
static bool StreamReuseMatches(const StreamBuffer& stream, uint64_t vaddr, uint64_t size, uint64_t offset) {
	static thread_local std::array<uint8_t, BufferCache::CACHING_PAGESIZE> fresh;
	if (Common::GuestMemory::AliasReadFixture()) {
		LibKernel::Memory::CopyThroughAlias("stream_reuse", vaddr, fresh.data(), size);
	} else if (!LibKernel::Memory::CopySparseMemory(vaddr, fresh.data(), size)) {
		EXIT("BufferCache: failed to read sparse guest buffer memory\n");
	}
	(void)EopAtGpu::OverlayPending(vaddr, fresh.data(), size);
	Bump(g_stream_reuse_stats.verified);
	if (std::memcmp(fresh.data(), stream.Mapped().data() + offset, size) == 0) {
		return true;
	}
	static std::atomic<uint32_t> logged {0};
	Bump(g_stream_reuse_stats.diffs);
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
		uint64_t first = 0;
		while (first < size && fresh[first] == stream.Mapped()[offset + first]) {
			first++;
		}
		std::printf("BufferCache: KYTY_STREAM_REUSE=2 diff at 0x%016" PRIx64 "+0x%" PRIx64 " first byte +0x%" PRIx64
		            " ring offset 0x%" PRIx64 "\n",
		            vaddr, size, first, offset);
	}
	return false;
}

// The stream copy of ObtainBuffer, on the command processor or on the recorder thread
// (KYTY_RECORDER_HOST_COPY): the guest bytes with the pending labels overlaid (`overlaid` set when some were).
static bool CopyStreamBytes(uint64_t vaddr, uint8_t* mapped, uint64_t size, bool* overlaid = nullptr) {
	if (!LibKernel::Memory::CopySparseMemory(vaddr, mapped, size)) {
		return false;
	}
	const bool any = EopAtGpu::OverlayPending(vaddr, mapped, size);
	if (overlaid != nullptr) {
		*overlaid = any;
	}
	return true;
}

namespace RecorderHostCopy {
namespace {

// 0 = off, 1 = on (default, also when unset), 2 = on with checks: the command processor also copies the bytes at
// reservation time and the recorder compares its copy with them (a difference is a guest write
// in between, counted and logged; the recorder's bytes are kept).
int Mode() {
	static std::atomic<int64_t> once {Common::OnceUnset};
	return static_cast<int>(Common::Once(once, [] {
		const char* value = std::getenv("KYTY_RECORDER_HOST_COPY");
		const auto  v     = value != nullptr ? std::strtol(value, nullptr, 10) : 1;
		const int   mode  = v == 1 || v == 2 ? static_cast<int>(v) : 0;
		std::printf("BufferCache: KYTY_RECORDER_HOST_COPY=%d (stream copies on the recorder thread)\n", mode);
		std::fflush(stdout);
		return mode;
	}));
}

// Followed by `size` snapshot bytes in mode 2.
struct Call {
	uint8_t* mapped;
	uint64_t vaddr;
	uint64_t size;
	bool     timed;
	bool     check;
};

// Producer (GPU thread) state, and the recorder's progress.
PendingRanges         g_pending;
uint64_t              g_issued = 0;
std::atomic<uint64_t> g_done {0};

// Stats. Copy times are sampled (1 copy in 8, scaled), split by thread and by AB arm.
constexpr uint64_t    Sample = 8;
uint64_t              g_sample_counter = 0;
std::array<uint64_t, 2> g_direct {}, g_direct_bytes {}, g_direct_back_ns {}, g_direct_front_ns {};
std::array<uint64_t, 2> g_deferred {}, g_deferred_bytes {};
std::array<std::atomic<uint64_t>, 2> g_recorder_ns {};
uint64_t g_overlap_drains = 0, g_signal_drains = 0, g_drain_ns = 0;
std::atomic<uint64_t> g_read_failures {0};
std::atomic<uint64_t> g_checked {0}, g_check_diffs {0};

uint64_t NowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

size_t Arm() {
	return PerfStats::AbArmOff() ? 0u : 1u;
}

void Run(void* data) {
	const auto& c  = *static_cast<const Call*>(data);
	const auto  t0 = c.timed ? NowNs() : 0;
	if (!CopyStreamBytes(c.vaddr, c.mapped, c.size)) {
		// The guest unmapped the range before the GPU read it: zeros, as an unbacked read.
		std::memset(c.mapped, 0, static_cast<size_t>(c.size));
		if (g_read_failures.fetch_add(1, std::memory_order_relaxed) < 4) {
			std::printf("BufferCache: KYTY_RECORDER_HOST_COPY: guest range 0x%016" PRIx64 "+0x%" PRIx64
			            " unreadable at copy time, zero-filled\n",
			            c.vaddr, c.size);
			std::fflush(stdout);
		}
	}
	if (c.timed) {
		g_recorder_ns[Arm()].fetch_add((NowNs() - t0) * Sample, std::memory_order_relaxed);
	}
	if (c.check) {
		const auto* snapshot = static_cast<const uint8_t*>(data) + sizeof(Call);
		g_checked.fetch_add(1, std::memory_order_relaxed);
		if (std::memcmp(snapshot, c.mapped, static_cast<size_t>(c.size)) != 0 &&
		    g_check_diffs.fetch_add(1, std::memory_order_relaxed) < 16) {
			uint64_t first = 0;
			while (snapshot[first] == c.mapped[first]) {
				first++;
			}
			std::printf("BufferCache: KYTY_RECORDER_HOST_COPY=2 guest bytes changed after the reservation: 0x%016" PRIx64
			            "+0x%" PRIx64 " first byte +0x%" PRIx64 "\n",
			            c.vaddr, c.size, first);
			std::fflush(stdout);
		}
	}
	g_done.fetch_add(1, std::memory_order_release);
}

void Drain(uint64_t& counter) {
	const auto t0 = NowNs();
	CmdRecord::Drain();
	g_drain_ns += NowNs() - t0;
	counter++;
	g_pending.Clear();
}

// GPU thread: queues the copy for the recorder; false when the caller must copy now. `capturing`:
// the scheduler records this command buffer on the recorder thread (else no recorder ring, e.g. tests).
bool Defer(const StreamBuffer& stream, uint8_t* mapped, uint64_t vaddr, uint64_t size, bool timed, bool capturing) {
	const int mode = Mode();
	if (mode == 0 || !capturing || PerfStats::AbOff("recorder_host_copy") || CmdRecord::Mode() != 1 ||
	    !PerfStats::IsGpuThread() || !stream.IsCoherent() || EopAtGpu::Enabled() || LateRead::Enabled()) {
		return false;
	}
	g_pending.Prune(g_done.load(std::memory_order_acquire));
	g_pending.Add(vaddr, vaddr + size, g_issued++);
	const Call call {mapped, vaddr, size, timed, mode == 2};
	if (mode == 2) {
		static thread_local std::vector<uint8_t> data;
		data.resize(sizeof(Call) + size);
		std::memcpy(data.data(), &call, sizeof(Call));
		if (!CopyStreamBytes(vaddr, data.data() + sizeof(Call), size)) {
			EXIT("BufferCache: failed to read sparse guest buffer memory\n");
		}
		CmdRecord::Call(&Run, data.data(), data.size());
	} else {
		CmdRecord::Call(&Run, &call, sizeof(call));
	}
	return true;
}

} // namespace

void NoteCpWrite(uint64_t address, uint64_t size) {
	if (!g_pending.Empty() && PerfStats::IsGpuThread() &&
	    g_pending.NeedsDrain(address, size, g_done.load(std::memory_order_acquire))) {
		Drain(g_overlap_drains);
	}
}

bool NonePending() noexcept {
	return g_issued == g_done.load(std::memory_order_acquire);
}

void DrainPending() {
	// g_issued and g_pending belong to the GPU thread (an unmap during shutdown runs on the caller's thread).
	if (!PerfStats::IsGpuThread()) {
		return;
	}
	if (g_issued == g_done.load(std::memory_order_acquire)) {
		g_pending.Clear();
		return;
	}
	Drain(g_signal_drains);
}

void Report(double seconds, uint64_t frames) {
	const auto f = static_cast<double>(std::max<uint64_t>(frames, 1));
	if (g_direct[0] + g_direct[1] + g_deferred[0] + g_deferred[1] == 0 || seconds <= 0.0) {
		return;
	}
	for (size_t arm = 0; arm < 2; arm++) {
		std::printf("PERF hostcopy %.1fs arm%zu: frames=%" PRIu64 " direct=%.0f/frame (%.0f B/frame) back=%.3fms/frame"
		            " front=%.3fms/frame deferred=%.0f/frame (%.0f B/frame) recorder=%.3fms/frame\n",
		            seconds, arm, frames, static_cast<double>(g_direct[arm]) / f,
		            static_cast<double>(g_direct_bytes[arm]) / f, static_cast<double>(g_direct_back_ns[arm]) / 1e6 / f,
		            static_cast<double>(g_direct_front_ns[arm]) / 1e6 / f, static_cast<double>(g_deferred[arm]) / f,
		            static_cast<double>(g_deferred_bytes[arm]) / f,
		            static_cast<double>(g_recorder_ns[arm].exchange(0, std::memory_order_relaxed)) / 1e6 / f);
	}
	std::printf("PERF hostcopy %.1fs: drains overlap=%" PRIu64 " signal=%" PRIu64 " wait=%.3fms/frame"
	            " read_failures=%" PRIu64 " checked=%" PRIu64 " diffs=%" PRIu64 "\n",
	            seconds, g_overlap_drains, g_signal_drains, static_cast<double>(g_drain_ns) / 1e6 / f,
	            g_read_failures.load(std::memory_order_relaxed), g_checked.exchange(0, std::memory_order_relaxed),
	            g_check_diffs.load(std::memory_order_relaxed));
	g_direct = g_direct_bytes = g_direct_back_ns = g_direct_front_ns = g_deferred = g_deferred_bytes = {};
	g_overlap_drains = g_signal_drains = g_drain_ns = 0;
}

} // namespace RecorderHostCopy

std::pair<Buffer*, uint64_t> BufferCache::ObtainBuffer(uint64_t vaddr, uint64_t size,
                                                       bool is_written, bool is_texel_buffer,
                                                       BufferId id) {
	GpuCapture::Touch(vaddr, size, is_written ? GpuCapture::Out::Buffer : GpuCapture::Out::None);
	auto& command = m_scheduler.Current();
	if (command.IsInvalid() || !GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: buffer request requires a recording command buffer\n");
	}

	const bool imported_range = m_import && !is_written && size <= CACHING_PAGESIZE &&
	                            IsImportedRange(vaddr, size);
	if (imported_range) {
		g_import_stats.stream_skips.fetch_add(1, std::memory_order_relaxed);
	}
	// KYTY_FEX_FIXTURE_ALIAS_READ: the CPU probe below may create a tracker region and a hit returns an earlier copy, so a stream
	// candidate's exact range is admitted first. Otherwise SynchronizeBuffer admits its page envelope, a superset.
	if (Common::GuestMemory::AliasReadFixture() && !is_written && size <= CACHING_PAGESIZE) {
		LibKernel::Memory::AdmitAliasPages("stream", vaddr, size, 1);
	}
	// A formatted read of a GPU-written image reads the image, not the guest bytes: GPU image writes
	// do not mark the tracker's pages GPU-modified, so the range can still look streamable.
	const auto image = is_texel_buffer && !is_written ? m_texture_cache.FindImageFromRange(vaddr, size)
	                                                  : ImageId {};
	auto       end   = vaddr + size;
	// Not grown over a GPU-written buffer page: InvalidateMemoryFromGPU only marks images starting
	// at a written address, so that image still looks current and its download would overwrite it.
	bool written_past_read = false;
	if (image) {
		const auto image_end = [&] {
			std::scoped_lock lock {m_texture_cache.m_lock};
			const auto&      range = m_texture_cache.m_slot_images[image].info.data;
			return range.address == vaddr ? range.End() : end;
		}();
		if (image_end > end) {
			written_past_read = m_memory_tracker.IsRegionGpuModified(end, image_end - end);
			end               = written_past_read ? end : image_end;
		}
	}
	if (!m_scheduler.Context().GuestComputeOwner() && !is_written && size <= CACHING_PAGESIZE && !imported_range &&
	    !m_memory_tracker.IsRegionGpuModified(vaddr, size) &&
	    m_memory_tracker.IsRegionCpuModified(vaddr, size) && (!image || written_past_read)) {
		const auto alignment = std::max<uint64_t>(
		    m_graphics.physical_device_properties.limits.minUniformBufferOffsetAlignment, 1);
		auto&                  stream = StreamRing();
		const int              reuse  = StreamReuseMode();
		const StreamReuse::Key key {vaddr, size, &stream};
		StreamReuse::Stamp     stamp {};
		if (reuse != 0) {
			// Read before the copy: a store or packet after this point changes them.
			stamp = {StreamPacketEpoch(), StreamStoreEpoch(), m_scheduler.CurrentTick(), stream.Laps()};
			uint64_t   reused = 0;
			const auto result = m_stream_reuse->Find(key, stamp, reused);
			Bump(g_stream_reuse_stats.results[static_cast<size_t>(result)]);
			if (result == StreamReuse::Result::Hit) {
				if (reuse == 2) {
					RecorderHostCopy::DrainPending(); // the earlier copy may still be queued on the recorder
				}
				if (reuse != 2 || StreamReuseMatches(stream, vaddr, size, reused)) {
					Bump(g_stream_reuse_stats.hit_bytes, size);
					return {&stream, reused};
				}
				m_stream_reuse->Forget(key);
			}
		}
		auto [mapped, offset] = stream.Map(size, alignment, false);
		if (mapped != nullptr) {
			namespace H   = RecorderHostCopy;
			// Deferred copies never overlay: Defer is off while KYTY_EOP_AT_GPU holds labels.
			bool overlaid    = false;
			const bool timed = PerfStats::Enabled() && H::g_sample_counter++ % H::Sample == 0;
			const auto arm   = timed ? H::Arm() : 0;
			// Producer time either way: the copy, or queuing it for the recorder.
			const auto t0 = timed ? H::NowNs() : 0;
			// Biased guest memory is read at its packet, through the resource scope: never deferred. The FEX identity
			// view never defers either: the recorder thread has no hardware TSO and must not take guest faults.
			if (!Common::GuestMemory::FexDomain() && H::Defer(stream, mapped, vaddr, size, timed, m_scheduler.Capturing())) {
				if (PerfStats::Enabled()) {
					H::g_deferred[H::Arm()]++;
					H::g_deferred_bytes[H::Arm()] += size;
					if (timed) {
						auto& ns = CpPipeline::IsBackThread() ? H::g_direct_back_ns : H::g_direct_front_ns;
						ns[arm] += (H::NowNs() - t0) * H::Sample;
					}
				}
			} else {
				// KYTY_FEX_FIXTURE_ALIAS_READ: admitted above; pending labels are overlaid, so an overlaid copy is not kept for reuse.
				if (Common::GuestMemory::AliasReadFixture()) {
					LibKernel::Memory::ReadThroughAlias("stream", vaddr, mapped, size);
					overlaid = EopAtGpu::OverlayPending(vaddr, mapped, size);
				} else if (Common::GuestMemory::base != 0 ? !m_scheduler.Context().CopyGuestComputeBacking(vaddr, mapped, size)
				                                   : !CopyStreamBytes(vaddr, mapped, size, &overlaid)) {
					EXIT("BufferCache: failed to read sparse guest buffer memory\n");
				}
				if (PerfStats::Enabled()) {
					H::g_direct[H::Arm()]++;
					H::g_direct_bytes[H::Arm()] += size;
					if (timed) {
						auto& ns = CpPipeline::IsBackThread() ? H::g_direct_back_ns : H::g_direct_front_ns;
						ns[arm] += (H::NowNs() - t0) * H::Sample;
					}
				}
			}
			stream.Commit();
			Bump(g_stream_reuse_stats.fresh);
			Bump(g_stream_reuse_stats.fresh_bytes, size);
			if (reuse != 0) {
				// A copy holding pending labels is not kept: their delivery would not reach it.
				if (overlaid) {
					Bump(g_stream_reuse_stats.overlaid);
					m_stream_reuse->Forget(key);
				} else {
					stamp.tick = m_scheduler.CurrentTick();
					stamp.lap  = stream.Laps(); // Map may have wrapped
					m_stream_reuse->Store(key, stamp, offset);
				}
			}
			if (LateRead::Enabled() && !m_import && !LateRead::NetOnly()) [[unlikely]] {
				LateRead::Bind(vaddr, size, LateRead::PathStream);
			}
			return {&stream, offset};
		}
	}

	if (IsBufferInvalid(id) || !m_slot_buffers[id].IsInBounds(vaddr, end - vaddr)) {
		id = FindBuffer(vaddr, end - vaddr);
	}
	static uint32_t shader_logs = 0;
	if (m_import_shader != 0 && ImportLogEnabled() && (m_slot_buffers[id].IsImported() || shader_logs++ < 64)) {
		LOGF("BufferCache: KYTY_MEM_IMPORT shader 0x%016" PRIx64 " binds 0x%016" PRIx64 "+0x%" PRIx64
		     " written=%d imported=%d\n",
		     m_import_shader, vaddr, size, is_written ? 1 : 0, m_slot_buffers[id].IsImported() ? 1 : 0);
	}
	if (m_slot_buffers[id].IsImported() && (m_import_shader != 0 || (is_written && !ImportGpuWrites()))) {
		const auto& imported = m_slot_buffers[id];
		g_import_stats.write_demotes.fetch_add(1, std::memory_order_relaxed);
		if (ImportLogEnabled()) {
			LOGF("BufferCache: KYTY_MEM_IMPORT gpu %s 0x%016" PRIx64 "+0x%" PRIx64
			     ": buffer 0x%016" PRIx64 "+0x%" PRIx64 " back to device memory\n",
			     is_written ? "write" : "read", vaddr, size, imported.CpuAddress(), imported.Size());
		}
		DemoteImported(imported.CpuAddress(), imported.Size());
		id = FindBuffer(vaddr, end - vaddr);
	}
	auto& buffer = m_slot_buffers[id];
	TouchBuffer(buffer);
	NoteUse(vaddr, size);
	// Imported GPU-written bytes change under the GPU by design: not checked.
	if (!is_written && LateRead::Enabled() &&
	    (m_import ? buffer.IsImported() && !m_memory_tracker.IsRegionGpuModified(vaddr, size)
	              : !LateRead::NetOnly())) [[unlikely]] {
		// With KYTY_MEM_IMPORT only imported ranges are checked (copies are snapshots).
		const bool added = LateRead::Bind(vaddr, size, buffer.leaped ? LateRead::PathRing : LateRead::PathFixed,
		                                  buffer.IsImported() ? buffer.CpuAddress() : 0,
		                                  buffer.IsImported() ? buffer.Size() : 0);
		if (added && buffer.IsImported() && LateRead::Watch() != 0) {
			// After the entry exists: the guest's next write to these pages faults into the hook.
			const auto start = LateRead::NowNs();
			m_memory_tracker.ForEachUploadRange(
			    vaddr, size, false, [](uint64_t, uint64_t) noexcept {}, []() noexcept {}, false);
			auto&           st = LateRead::S();
			std::lock_guard lock(st.mutex);
			st.protect_ns += LateRead::NowNs() - start;
		}
	}
	if (is_written) {
		WaitPendingPublishes(vaddr, size, false);
		EagerNoteWrite(vaddr, size);
	}
	(void)SynchronizeBuffer(buffer, vaddr, end - vaddr, is_written, is_texel_buffer, image);
	NoteTouch(vaddr, end - vaddr); // after its own uploads, which its commands follow
	if (is_written) {
		if (buffer.IsImported()) {
			LateRead::NoteBackingWrite(vaddr, size, true); // the GPU writes guest memory itself
		}
		{
			std::lock_guard ranges_lock(m_gpu_ranges_mutex);
			m_gpu_modified_ranges.Add(vaddr, size);
		}
		CpPipeline::NoteBoundWrite(vaddr, size);
		ForgetColorMetadataChecks(vaddr, size);
		NoteBufferWrite(vaddr, size);
	}
	return {&buffer, buffer.Offset(vaddr)};
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBufferForImage(uint64_t vaddr, uint64_t size) {
	const bool uses_attachment_snapshot = !m_scheduler.Context().GuestDrawAttachmentSnapshot(vaddr,size).empty();
	if (!uses_attachment_snapshot) {
		// BeginGuestDrawResources checks that the input leases and draw targets are physically disjoint.
		if (m_guest_compute_read_import && size % 4 == 0 && vaddr % m_graphics.StorageMinAlignment() == 0 &&
		    !IsRegionGpuModified(vaddr, size) && !HasGpuDirtyBytes(vaddr, size)) {
			if (auto* imported = ImportGuestComputeRead(vaddr, size, /*draw_image_source=*/true)) {
				PerfStats::Add(PerfStats::Counter::GuestImportedImageReadBytes, size);
				return {imported, imported->Offset(vaddr)};
			}
		}
		const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
		if (owner != nullptr && *owner) {
			auto& buffer = m_slot_buffers[*owner];
			if (buffer.IsInBounds(vaddr, size)) {
				TouchBuffer(buffer);
				NoteUse(vaddr, size);
				(void)SynchronizeBuffer(buffer, vaddr, size, false, false);
				NoteTouch(vaddr, size);
				return {&buffer, buffer.Offset(vaddr)};
			}
		}
		if (IsRegionGpuModified(vaddr, size)) {
			return ObtainBuffer(vaddr, size, false, false);
		}
	}

	PerfStats::Add(PerfStats::Counter::ImageSourceUploadBytes, size);
	if (PerfStats::Enabled() && !uses_attachment_snapshot && m_scheduler.Context().GuestComputeOwner()) {
		PerfStats::Add(PerfStats::Counter::GuestScopeImageSourceUploadBytes, size);
	}
	return UploadMemory(m_graphics, m_scheduler, m_staging_buffer, size, 16,
	    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer,
	    [&](uint8_t* mapped, uint64_t) {
		// Biased guest memory: the shared backing only, from the resource scope when one is open.
		if (Common::GuestMemory::base != 0) {
			if (Common::GuestMemory::AliasReadFixture()) {
				LibKernel::Memory::CopyThroughAlias("image_source", vaddr, mapped, size);
			} else if (!m_scheduler.Context().CopyGuestComputeBacking(vaddr, mapped, size, false)) {
				EXIT("BufferCache: failed to read mapped guest image backing\n");
			}
			return;
		}
		// Private mappings are copied and backing holes read as zeros, like buffer uploads; a range
		// outside the guest address space reads as zeros too. A watched page the identity view could
		// not serve stops here, as ObtainBuffer does: its bytes are unknown, not zeros.
		bool refused = false;
		if (!LibKernel::Memory::CopySparseMemory(vaddr, mapped, size, &refused)) {
			if (refused) {
				EXIT("BufferCache: failed to read sparse guest image memory\n");
			}
			std::memset(mapped, 0, static_cast<size_t>(size));
		}
	});
}

void BufferCache::FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds) {
	if ((vaddr & 3u) != 0 || size == 0 || (size & 3u) != 0 || size > UINT64_MAX - vaddr) {
		EXIT("BufferCache: fill range must be dword aligned\n");
	}
	if (is_gds) {
		if (vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - vaddr) {
		EXIT("BufferCache: GDS fill range is out of bounds, vaddr=0x%016" PRIx64
		     " size=0x%016" PRIx64 " gds_size=0x%016" PRIx64 "\n",
		     vaddr, size, m_gds_buffer.Size());
		}
		m_gds_buffer.Fill(vaddr, size, value);
		return;
	}
	if (vaddr == 0) {
		EXIT("BufferCache: invalid fill memory address\n");
	}
	(void)m_texture_cache.ClearMeta(vaddr);
	if (!IsRegionGpuModified(vaddr, size)) {
		BeforeCpuWrite(vaddr, size);
		LateRead::NoteBackingWrite(vaddr, size, true);
		(void)m_scheduler.Context().InvalidateMemory(vaddr, size);
		auto* destination = reinterpret_cast<uint32_t*>(vaddr);
		std::fill(destination, destination + size / sizeof(uint32_t), value);
		LateRead::NoteBackingWrite(vaddr, size, true);
		return;
	}

	m_texture_cache.PrepareBufferWrite(vaddr, size, RefreshProf::GpuFill);
	auto [dst, dst_offset] = ObtainBuffer(vaddr, size, true, true);
	dst->Fill(dst_offset, size, value);
}

void BufferCache::FillClearedImage(uint64_t vaddr, uint64_t size, uint32_t value) {
	m_texture_cache.PrepareBufferWrite(vaddr, size, RefreshProf::GpuFill, true);
	if (IsRegionGpuModified(vaddr, size)) {
		auto [dst, dst_offset] = ObtainBuffer(vaddr, size, true, true);
		dst->Fill(dst_offset, size, value);
		return;
	}
	if (const auto tick = m_texture_cache.WriteBackTick(vaddr, size); tick != 0) {
		m_scheduler.Wait(tick);
		m_scheduler.WaitPriorityOperations(tick);
	}
	BeforeCpuWrite(vaddr, size);
	// Not RenderContext::InvalidateMemory, which would upload the cleared image again.
	InvalidateMemory(vaddr, size);
	m_scheduler.Context().GetImageHeap().InvalidateMemory(vaddr, size);
	std::array<uint32_t, CACHING_PAGESIZE / sizeof(uint32_t)> block;
	block.fill(value);
	for (uint64_t offset = 0; offset < size; offset += sizeof(block)) {
		if (!LibKernel::Memory::TryWriteBacking(vaddr + offset, block.data(),
		                                        std::min<uint64_t>(sizeof(block), size - offset))) {
			FillBuffer(vaddr, size, value, false);
			return;
		}
	}
}

void BufferCache::CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
                             bool src_gds) {
	const bool dst_memory = !dst_gds;
	const bool src_memory = !src_gds;
	if ((dst_memory && dst_vaddr == 0) || (src_memory && src_vaddr == 0) || size == 0 ||
	    ((dst_gds || src_gds) && ((dst_vaddr | src_vaddr | size) & 3u) != 0) ||
	    size > UINT64_MAX - dst_vaddr || size > UINT64_MAX - src_vaddr || (dst_gds && src_gds) ||
	    (dst_gds && (dst_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - dst_vaddr)) ||
	    (src_gds && (src_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - src_vaddr))) {
		EXIT("BufferCache: invalid copy range, src=0x%016" PRIx64 " dst=0x%016" PRIx64
		     " size=0x%016" PRIx64 " src_gds=%d dst_gds=%d\n",
		     src_vaddr, dst_vaddr, size, static_cast<int>(src_gds), static_cast<int>(dst_gds));
	}
	// A copy into whole levels of a GPU-written image lands on its GPU contents, not stale guest
	// bytes, while no buffer holds the range.
	if (src_memory && dst_memory && !IsRegionRegistered(dst_vaddr, size) &&
	    m_texture_cache.CopyToImage(dst_vaddr, src_vaddr, size)) {
		return;
	}
	if (src_memory && dst_memory && !IsRegionGpuModified(dst_vaddr, size) &&
	    !IsRegionGpuModified(src_vaddr, size) && !m_texture_cache.FindImageFromRange(src_vaddr, size)) {
		// KYTY_FEX_FIXTURE_ALIAS_READ: the copy below reads through the guest address, with no admission.
		if (Common::GuestMemory::AliasReadFixture()) {
			LibKernel::Memory::AliasReadRefuseTerminal(LibKernel::Memory::AliasReadRefusal::RawReadGpuDirty, "dma_copy", src_vaddr, size);
		}
		BeforeCpuWrite(dst_vaddr, size);
		LateRead::NoteBackingWrite(dst_vaddr, size, true);
		std::memcpy(reinterpret_cast<void*>(dst_vaddr), reinterpret_cast<const void*>(src_vaddr),
		            size);
		LateRead::NoteBackingWrite(dst_vaddr, size, true);
		m_memory_tracker.MarkRegionAsCpuModified(dst_vaddr, size);
		m_texture_cache.DropEvictedClears(dst_vaddr, size);
		return;
	}

	auto& command = m_scheduler.Current();
	if (dst_memory) {
		m_texture_cache.PrepareBufferWrite(dst_vaddr, size, RefreshProf::GpuCopy);
	}
	const auto src_id      = src_memory ? FindBuffer(src_vaddr, size) : BufferId {};
	const auto dst_id      = dst_memory ? FindBuffer(dst_vaddr, size) : BufferId {};
	auto [src, src_offset] = src_memory ? ObtainBuffer(src_vaddr, size, false, true, src_id)
	                                    : std::pair {&m_gds_buffer, src_vaddr};
	auto [dst, dst_offset] = dst_memory ? ObtainBuffer(dst_vaddr, size, true, true, dst_id)
	                                    : std::pair {&m_gds_buffer, dst_vaddr};
	dst->CopyFrom(command, *src, src_offset, dst_offset, size);
}

bool BufferCache::IsRegionRegistered(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid registered-region query\n");
	}
	// Cached buffers are ordered and non-overlapping. The last buffer beginning before the query
	// end is therefore the only possible intersection.
	const auto candidate = m_buffers.lower_bound(vaddr + size);
	if (candidate == m_buffers.begin()) {
		return false;
	}
	const auto& [address, id] = *std::prev(candidate);
	return address + m_slot_buffers[id].Size() > vaddr;
}

void BufferCache::MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0) {
			m_checked_color_metadata[slot].Add(vaddr, size);
		}
	}
}

bool BufferCache::IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0 && !m_checked_color_metadata[slot].Contains(vaddr, size)) {
			return false;
		}
	}
	return true;
}

void BufferCache::ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size, bool binding) {
	if (ImageHeapPolicy::DccGateEnabled()) {
		m_watched_metadata.Touch(vaddr, size);
	}
	for (auto& checked: m_checked_color_metadata) {
		if (checked.Intersects(vaddr, size)) {
			checked.Subtract(vaddr, size);
			m_color_metadata_epoch.fetch_add(1, std::memory_order_relaxed);
		}
	}
}

void BufferCache::ReadGpuModified() {
	std::vector<std::pair<uint64_t, uint64_t>> dirty;
	for (const auto& [vaddr, id]: m_buffers) {
		const auto& buffer = m_slot_buffers[id];
		if (IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			dirty.emplace_back(buffer.CpuAddress(), buffer.Size());
		}
	}
	for (const auto& [vaddr, size]: dirty) {
		ReadMemory(vaddr, size);
	}
}

bool BufferCache::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionGpuModified(vaddr, size);
}

bool BufferCache::WaitReadbacksUntil(std::chrono::steady_clock::time_point deadline) {
	return !m_readback_queue || m_readback_queue->WaitUntil(m_readback_queue->LastTick(),deadline);
}

bool BufferCache::HasGpuDirtyBytes(uint64_t vaddr, uint64_t size, bool wait_eager) {
	// KYTY_QUEUE_WRITER_DRAWS: a queued writer draw covering the range binds (marks) it first.
	(void)CpPipeline::ReadHazard(vaddr, size);
	// Dirty bytes only exist on GPU-dirty tracker pages; the page bits are cheaper to test.
	if (GuestGpu::IsGpuThread() && !m_memory_tracker.MaybeGpuModifiedOnGpuThread(vaddr, size)) {
		return false;
	}
	// Bytes of a fault readback still in flight left the dirty set but are not published yet.
	bool intersects = false;
	{
		std::lock_guard ranges_lock(m_gpu_ranges_mutex);
		intersects = m_gpu_modified_ranges.Intersects(vaddr, size);
	}
	if (intersects || !AsyncFaultReadbacks()) {
		return intersects;
	}
	const auto pending = FindPendingPublish(vaddr, size); // queued readbacks first, then eager downloads
	if (pending == nullptr || !m_eager || pending != FindEagerPublish(vaddr, size)) {
		return pending != nullptr;
	}
	// Only eager downloads hold these pages: bytes they do not download are clean.
	if (FindEagerPublish(vaddr, size, true) == nullptr) {
		return false;
	}
	if (!wait_eager || !GuestGpu::IsGpuThread()) {
		return true;
	}
	// Their batch only has to complete; reading the window back would also wait for its latest writer.
	WaitEager(vaddr, size, EagerWait::Read);
	return HasGpuDirtyBytes(vaddr, size); // a write bound since keeps its bytes dirty
}

bool BufferCache::HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	return m_gpu_modified_ranges.Contains(vaddr, size);
}

bool BufferCache::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionCpuModified(vaddr, size);
}

// KYTY_BUFFER_IDLE_FRAMES (default 60; 0 = only under memory pressure): buffers no draw or
// dispatch touched for this many frames are collected even below the memory trigger. Each
// registered buffer keeps its pages write-watched and in the BDA page table, so stale ones over
// memory the guest rewrites cost faults and synchronizations for data nothing reads.
static uint64_t BufferIdleFrames() {
	static const uint64_t frames = [] {
		const char* value = std::getenv("KYTY_BUFFER_IDLE_FRAMES");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : uint64_t {60};
	}();
	return frames;
}

void BufferCache::RunGarbageCollector() {
	const auto tick = m_gc_tick++;
	if (m_graphics.CanReportMemoryUsage()) {
		m_total_used_memory = m_graphics.GetDeviceMemoryUsage();
	}
	const auto pass = BufferCachePolicy::PlanGc(m_total_used_memory, m_trigger_gc_memory,
	                                            m_critical_gc_memory, tick, BufferIdleFrames());
	if (!pass.run) {
		return;
	}

	const bool     aggressive = pass.aggressive;
	const uint64_t age        = pass.age;
	const size_t   limit      = aggressive ? 64 : 32;

	std::vector<BufferId> dirty_buffers;
	size_t                retire_count = 0;
	bool                  bda_read     = false;
	const auto            collect      = [&](BufferId id) {
		auto& buffer = m_slot_buffers[id];
		if (buffer.bda_read != bda_read) {
			return false;
		}
		// The memory tracker cannot hold address 0.
		if (buffer.CpuAddress() == 0) {
			return false;
		}
		WaitPendingPublishes(buffer.CpuAddress(), buffer.Size());
		m_memory_tracker.ValidateGpuDirtyOwnership(m_gpu_modified_ranges, buffer.CpuAddress(),
		                                           buffer.Size(), "garbage collection");
		const bool dirty = m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size());
		if (dirty && !aggressive) {
			return false;
		}
		if (dirty) {
			EXIT_NOT_IMPLEMENTED(!DownloadBufferMemory<true>(buffer, buffer.CpuAddress(), buffer.Size()));
			dirty_buffers.push_back(id);
		} else {
			m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
			DeleteBuffer(id);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferEvictions);
		}
		return ++retire_count == limit;
	};
	m_lru_cache.ForEachItemBelow(tick - age, collect);
	if (BufferCachePolicy::CollectsBdaRead(pass, retire_count)) {
		bda_read = true;
		m_lru_cache.ForEachItemBelow(tick - age, collect);
	}
	if (dirty_buffers.empty()) {
		return;
	}

	// Publish all queued downloads before releasing their tracked pages and owners.
	const auto completion_tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(completion_tick);
	m_scheduler.WaitRetired(completion_tick);
	m_scheduler.WaitPriorityOperations(completion_tick);
	for (const auto id: dirty_buffers) {
		auto& buffer = m_slot_buffers[id];
		m_memory_tracker.UnmarkRegionAsGpuModified(buffer.CpuAddress(), buffer.Size());
		m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
		Unregister(id);
		m_slot_buffers.erase(id);
	}
}

void BufferCache::ProcessFaultBuffer() {
	m_fault_manager.ProcessFaultBuffer();
}

// KYTY_BDA_SYNC_FLAG (default 1; 0 always takes the queue lock as before).
static bool BdaSyncFlag() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_BDA_SYNC_FLAG");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

bool BufferCache::HasPendingBdaSync() const noexcept {
	return !BdaSyncFlag() || m_bda_sync.Pending();
}

void BufferCache::SynchronizeBda(const RangeSet& mapped) {
	if (!HasPendingBdaSync()) {
		return;
	}
	// Take before walking: writes queued during synchronization remain pending.
	const auto pending = TakeBdaSync();
	const bool deferred = BeginDeferredUploads();
	pending.ForEach([&](uint64_t begin, uint64_t end) {
		mapped.ForEachInRange(begin, end - begin, [this](uint64_t start, uint64_t finish) {
			SynchronizeBuffersInRange(start, finish - start);
		});
	});
	if (deferred) {
		EndDeferredUploads();
	}
}

void BufferCache::QueueBdaSync(uint64_t vaddr, uint64_t size) {
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	m_bda_sync.Add(begin, end - begin);
}

RangeSet BufferCache::TakeBdaSync() {
	return m_bda_sync.Take();
}

void BufferCache::SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size) {
	const auto end = vaddr + size;
	auto       it  = m_buffers.upper_bound(vaddr);
	if (it != m_buffers.begin()) {
		--it;
	}
	for (; it != m_buffers.end() && it->first < end; ++it) {
		auto&      buffer = m_slot_buffers[it->second];
		const auto start  = std::max(buffer.CpuAddress(), vaddr);
		const auto finish = std::min(buffer.CpuAddress() + buffer.Size(), end);
		if (start < finish) {
			(void)SynchronizeBuffer(buffer, start, finish - start, false, false);
		}
	}
}

} // namespace Libs::Graphics
