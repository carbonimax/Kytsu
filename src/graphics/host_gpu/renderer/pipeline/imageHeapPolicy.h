#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_IMAGEHEAPPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_IMAGEHEAPPOLICY_H_

#include "graphics/host_gpu/rangeSet.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics::ImageHeapPolicy {

// Heap elements that select an image, by the image's serial. ImageHeap::ForEachChanged looks up
// the changed serials instead of scanning every element (the heap never shrinks).
class SerialIndex final {
public:
	void Add(uint64_t serial, uint32_t index) { m_by_serial[serial].push_back(index); }

	void Remove(uint64_t serial, uint32_t index) {
		const auto found = m_by_serial.find(serial);
		if (found == m_by_serial.end()) return;
		std::erase(found->second, index);
		if (found->second.empty()) m_by_serial.erase(found);
	}

	// Ascending, unique elements listed under a serial of `changes` for which `selects(index,
	// serial)` still holds; entries of elements that moved to another image fail that check.
	template <typename Changes, typename Selects>
	const std::vector<uint32_t>& Collect(const Changes& changes, Selects&& selects) {
		m_changed.clear();
		for (const auto& change: changes) {
			const auto found = m_by_serial.find(change.serial);
			if (found == m_by_serial.end()) continue;
			for (const auto index: found->second) {
				if (selects(index, change.serial)) m_changed.push_back(index);
			}
		}
		std::ranges::sort(m_changed);
		m_changed.erase(std::ranges::unique(m_changed).begin(), m_changed.end());
		return m_changed;
	}

private:
	std::unordered_map<uint64_t, std::vector<uint32_t>> m_by_serial;
	std::vector<uint32_t>                               m_changed;
};

// KYTY_HEAP_SERIAL_INDEX (default 1; 0 scans every element as before).
inline bool SerialIndexEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_HEAP_SERIAL_INDEX");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

// KYTY_DCC_GATE (default 0; 1 enables): ImageHeap::Rebind retries its DCC elements only when the
// watched color metadata generation or Image::serials moved. Off by default: the plain metadata
// path reads guest bytes, and a guest CPU write to metadata no cached buffer covers moves neither.
inline bool DccGateEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DCC_GATE");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

// Ranges an image heap applies color metadata clears from. The generation moves when a change
// (GPU write, download, write-back) touches one of them.
class WatchedRanges final {
public:
	void Watch(uint64_t address, uint64_t size) {
		if (size == 0) return;
		std::scoped_lock lock(m_mutex);
		m_ranges.Add(address, size);
	}

	void Touch(uint64_t address, uint64_t size) {
		std::scoped_lock lock(m_mutex);
		if (m_ranges.Intersects(address, size)) m_generation.fetch_add(1, std::memory_order_acq_rel);
	}

	[[nodiscard]] uint64_t Generation() const { return m_generation.load(std::memory_order_acquire); }

private:
	std::mutex            m_mutex;
	RangeSet              m_ranges;
	std::atomic<uint64_t> m_generation {1};
};

// The DCC retry pass state: (watched generation, Image::serials) at the last pass.
class DccGate final {
public:
	// True when the pass must run; records `state` then.
	bool ShouldRetry(bool enabled, bool stale, std::pair<uint64_t, uint64_t> state) {
		if (enabled && !stale && state == m_last) return false;
		m_last = state;
		return true;
	}

private:
	std::pair<uint64_t, uint64_t> m_last {0, 0};
};

} // namespace Libs::Graphics::ImageHeapPolicy

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_IMAGEHEAPPOLICY_H_ */
