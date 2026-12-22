#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_IMAGEPRESENCE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_IMAGEPRESENCE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Libs::Graphics {

// Counts the registered images per 64 KiB block of guest memory, readable without the texture
// cache lock. Blocks 16 GiB apart share a counter: a shared one only answers "maybe".
//
// A thread that wrote guest memory and gets false from MayHold needs no invalidation: any image
// added there since (Add) reads its texels after the write. Both threads store (the bytes, the
// count) and then read what the other one stored, so each needs a full fence between the two.
class ImagePresence {
public:
	// Before the image reads guest memory or watches its pages.
	void Add(uint64_t address, uint64_t size) {
		ForEachBlock(address, size, [](auto& count) { count.fetch_add(1, std::memory_order_relaxed); });
		std::atomic_thread_fence(std::memory_order_seq_cst);
	}
	// After the image stopped watching its pages.
	void Remove(uint64_t address, uint64_t size) {
		ForEachBlock(address, size, [](auto& count) { count.fetch_sub(1, std::memory_order_release); });
	}
	// False: no image overlaps the range. Any thread, after its writes to the range.
	[[nodiscard]] bool MayHold(uint64_t address, uint64_t size) {
		if (size == 0 || size > kMaxQuery) {
			return true;
		}
		std::atomic_thread_fence(std::memory_order_seq_cst);
		bool held = false;
		ForEachBlock(address, size, [&](auto& count) { held |= count.load(std::memory_order_acquire) != 0; });
		return held;
	}

	static constexpr uint32_t kBlockBits = 16;
	static constexpr size_t   kBlocks    = size_t {1} << 18u;
	static constexpr uint64_t kMaxQuery  = uint64_t {64} << kBlockBits;

private:
	template <typename Func>
	void ForEachBlock(uint64_t address, uint64_t size, Func&& func) {
		const uint64_t last = (address + size - 1) >> kBlockBits;
		for (uint64_t block = address >> kBlockBits; block <= last; block++) {
			func(m_counts[block & (kBlocks - 1)]);
		}
	}

	std::vector<std::atomic<uint32_t>> m_counts = std::vector<std::atomic<uint32_t>>(kBlocks);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_IMAGEPRESENCE_H_
