#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPENDINGWRITES_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPENDINGWRITES_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Libs::Graphics::CpPipeline {

// KYTY_QUEUE_WRITER_DRAWS: the guest ranges that queued buffer-writing draws will write, with the
// index of their record. A record's ranges stop mattering once the back has finished it: its
// bindings then marked them GPU-modified, so the usual synchronized reads see them. Owned by one
// thread (the GPU thread); ranges are added in record order.
class PendingWrites {
public:
	struct Hit {
		bool     found  = false;
		bool     shadow = false; // only shadow ranges (verify mode) overlap
		uint64_t record = 0;     // newest unfinished record whose range overlaps
	};

	void Add(uint64_t begin, uint64_t end, uint64_t record, bool shadow = false) {
		if (begin >= end) return;
		m_entries.push_back({begin, end, record, shadow});
		m_lo = std::min(m_lo, begin);
		m_hi = std::max(m_hi, end);
	}

	// Drops the ranges of records below `finished`.
	void Expire(uint64_t finished) {
		const auto first = std::find_if(m_entries.begin(), m_entries.end(),
		                                [&](const Entry& e) { return e.record >= finished; });
		if (first == m_entries.begin()) return;
		m_entries.erase(m_entries.begin(), first);
		Bounds();
	}

	void Clear() {
		m_entries.clear();
		m_lo = UINT64_MAX;
		m_hi = 0;
	}

	void ClearShadow() {
		if (std::erase_if(m_entries, [](const Entry& e) { return e.shadow; }) != 0) Bounds();
	}

	[[nodiscard]] bool   Empty() const { return m_entries.empty(); }
	[[nodiscard]] size_t Size() const { return m_entries.size(); }

	// The unfinished ranges (record >= finished) overlapping [begin, end).
	[[nodiscard]] Hit Overlap(uint64_t begin, uint64_t end, uint64_t finished) const {
		Hit hit;
		if (begin >= m_hi || end <= m_lo || begin >= end) return hit;
		bool real = false;
		for (const auto& e: m_entries) {
			if (e.record < finished || e.begin >= end || begin >= e.end) continue;
			hit.found  = true;
			hit.record = std::max(hit.record, e.record);
			real |= !e.shadow;
		}
		hit.shadow = hit.found && !real;
		return hit;
	}

private:
	struct Entry {
		uint64_t begin, end, record;
		bool     shadow;
	};

	void Bounds() {
		m_lo = UINT64_MAX;
		m_hi = 0;
		for (const auto& e: m_entries) {
			m_lo = std::min(m_lo, e.begin);
			m_hi = std::max(m_hi, e.end);
		}
	}

	std::vector<Entry> m_entries;
	uint64_t           m_lo = UINT64_MAX;
	uint64_t           m_hi = 0;
};

// KYTY_QUEUE_WRITER_DRAWS read checks (cpPipeline.cpp), callable from low-level readers: on the GPU
// thread, a read of [address, address + size) that a queued writer draw covers drains first. True
// when it drained and that writer has finished (the caller's synchronized read now sees its
// ranges). Other threads and an empty set return false at once.
[[nodiscard]] bool ReadHazard(uint64_t address, uint64_t size) noexcept;
// The same for `count` 4-byte loads, one address every `stride` entries (SRT walker loads).
[[nodiscard]] bool ReadHazards(const uint64_t* addresses, size_t count, size_t stride) noexcept;
// Verify mode: the guest range a buffer binding marks GPU-written (BufferCache::ObtainBuffer).
void NoteBoundWrite(uint64_t address, uint64_t size) noexcept;

} // namespace Libs::Graphics::CpPipeline

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPENDINGWRITES_H_
