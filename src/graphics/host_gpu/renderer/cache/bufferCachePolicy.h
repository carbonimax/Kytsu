#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_BUFFERCACHEPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_BUFFERCACHEPOLICY_H_

#include "graphics/host_gpu/rangeSet.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace Libs::Graphics::BufferCachePolicy {

// One BufferCache::RunGarbageCollector pass: whether it runs, and which LRU age it collects.
struct GcPass {
	bool     run        = false;
	bool     aggressive = false;
	uint64_t age        = 0;
	bool     idle       = false; // below the memory trigger
	bool     operator==(const GcPass&) const = default;
};

// Over the memory trigger, the pass collects buffers older than 160 frames (80 over the critical
// level). Below it, with idle_frames != 0, it collects buffers idle for idle_frames frames; the
// non-aggressive path only takes buffers without GPU-written data, so nothing is downloaded.
constexpr GcPass PlanGc(uint64_t used, uint64_t trigger, uint64_t critical, uint64_t tick,
                        uint64_t idle_frames) {
	const bool over_trigger = used >= trigger;
	if (!over_trigger && (idle_frames == 0 || tick <= idle_frames)) return {};
	const bool aggressive = over_trigger && used >= critical;
	const auto age = over_trigger ? std::min<uint64_t>(aggressive ? 80 : 160, tick) : idle_frames;
	return {true, aggressive, age, !over_trigger};
}

// A buffer shaders reach through the BDA page table refreshes no LRU age: collecting it clears its
// entry and the next shader lookup reads zero. Only a pass over the critical level that retired no
// other buffer takes them.
constexpr bool CollectsBdaRead(const GcPass& pass, size_t retired) {
	return pass.aggressive && retired == 0;
}

// Ranges any thread queues and one consumer takes whole. Pending() reads a flag set under the lock
// with each Add, so the consumer skips the lock (and its own) while nothing is queued; a range
// queued during that check is taken by the next call.
class PendingRanges final {
public:
	void Add(uint64_t address, uint64_t size) {
		std::lock_guard lock(m_mutex);
		m_ranges.Add(address, size);
		m_pending.store(true, std::memory_order_release);
	}

	[[nodiscard]] bool Pending() const noexcept { return m_pending.load(std::memory_order_acquire); }

	RangeSet Take() {
		std::lock_guard lock(m_mutex);
		m_pending.store(false, std::memory_order_relaxed);
		return std::exchange(m_ranges, {});
	}

	// Tests hold it to delay a producer.
	std::mutex& Mutex() { return m_mutex; }

private:
	std::mutex       m_mutex;
	RangeSet         m_ranges;
	std::atomic_bool m_pending {false};
};

} // namespace Libs::Graphics::BufferCachePolicy

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_BUFFERCACHEPOLICY_H_ */
