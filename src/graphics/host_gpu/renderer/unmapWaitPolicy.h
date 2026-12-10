#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UNMAPWAITPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UNMAPWAITPOLICY_H_

#include <algorithm>
#include <cstdint>
#include <cstdlib>

// KYTY_UNMAP_RANGE_WAIT (default 1, =0 waits for all GPU work as before): a guest unmap of a range that a cached buffer covers waits only
// for the GPU work that used the range, instead of finishing the whole queue (RenderContext::UnmapMemory).
// It falls back to the full finish whenever the range has state that work outside the use ticks could
// still change: images or image-heap tables on it, imported buffers, GPU-written bytes (their readback
// waits by itself), readbacks being published there, or a priority operation that may touch it.
// 1: on. 2: verify: the scoped wait, then the full finish, counting the unmaps whose bytes, GPU-written
// state or pending operations still changed during the full finish ("PERF unmapwait" misses).
namespace Libs::Graphics::UnmapWait {

enum class Reason : uint32_t {
	Scoped,      // the use ticks decide
	Texture,     // an image covers the range
	ImageHeap,   // image-heap descriptor tables were read from it
	Import,      // KYTY_MEM_IMPORT: buffers alias guest pages
	GpuModified, // GPU-written bytes, or readbacks of them still being published
	Priority,    // a queued or running priority operation may touch the range
	Untracked,   // the use ticks do not cover the range
	Count,
};

struct State {
	bool     texture      = false;
	bool     image_heap   = false;
	bool     import       = false;
	bool     gpu_modified = false;
	bool     priority     = false;
	uint64_t use_tick     = 0; // latest tick that used the range; 0: none, UINT64_MAX: unknown
	uint64_t current_tick = 0; // the command buffer being recorded
};

struct Decision {
	Reason   reason    = Reason::Scoped;
	uint64_t wait_tick = 0; // Scoped: tick to wait for (current_tick: submit it first), 0: none
};

[[nodiscard]] constexpr Decision Decide(const State& s) noexcept {
	if (s.texture) return {Reason::Texture, 0};
	if (s.image_heap) return {Reason::ImageHeap, 0};
	if (s.import) return {Reason::Import, 0};
	if (s.gpu_modified) return {Reason::GpuModified, 0};
	if (s.priority) return {Reason::Priority, 0};
	if (s.use_tick == UINT64_MAX) return {Reason::Untracked, 0};
	return {Reason::Scoped, std::min(s.use_tick, s.current_tick)};
}

// 0, 1 or 2 (unset: 1; any other value: 0).
[[nodiscard]] inline int Mode() noexcept {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_UNMAP_RANGE_WAIT");
		const auto  v     = value != nullptr ? std::strtol(value, nullptr, 10) : 1;
		return v == 1 || v == 2 ? static_cast<int>(v) : 0;
	}();
	return mode;
}

// Half-open [begin, end) against [vaddr, vaddr + size).
[[nodiscard]] constexpr bool Overlaps(uint64_t begin, uint64_t end, uint64_t vaddr, uint64_t size) noexcept {
	return size != 0 && begin < vaddr + size && vaddr < end;
}

} // namespace Libs::Graphics::UnmapWait

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UNMAPWAITPOLICY_H_
