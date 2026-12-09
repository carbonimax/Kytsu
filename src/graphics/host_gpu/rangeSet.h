#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RANGESET_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RANGESET_H_

#include "common/assert.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Libs::Graphics {

// Disjoint, non-touching half-open intervals, kept sorted in blocks of at most MaxBlock intervals.
// A lookup binary-searches the blocks and then one block (two small contiguous arrays); a change
// moves intervals inside one block instead of allocating and freeing a tree node.
class RangeSet final {
public:
	void Add(uint64_t address, uint64_t size) {
		const auto end   = End(address, size);
		// Every interval that overlaps or touches [address, end) merges into one.
		const auto first = FirstEnd(address, true);
		auto       it    = first;
		uint64_t   begin = address;
		uint64_t   last  = end;
		while (it.block < m_blocks.size()) {
			const auto& interval = At(it);
			if (interval.begin > last) {
				break;
			}
			begin = std::min(begin, interval.begin);
			last  = std::max(last, interval.end);
			Advance(it);
		}
		if (first.block < m_blocks.size()) {
			const auto next = Next(first);
			if (next.block == it.block && next.index == it.index && At(first).begin == begin &&
			    At(first).end == last) {
				return; // already one interval with exactly these bounds
			}
		}
		const Interval merged {begin, last};
		Splice(first, it, &merged, 1);
	}

	void Subtract(uint64_t address, uint64_t size) {
		const auto end   = End(address, size);
		const auto first = FirstEnd(address, false);
		if (first.block >= m_blocks.size() || At(first).begin >= end) {
			return;
		}
		Interval removed_first = At(first);
		Interval removed_last  = removed_first;
		auto     it            = first;
		while (it.block < m_blocks.size() && At(it).begin < end) {
			removed_last = At(it);
			Advance(it);
		}
		Interval keep[2];
		size_t   count = 0;
		if (removed_first.begin < address) {
			keep[count++] = {removed_first.begin, address};
		}
		if (removed_last.end > end) {
			keep[count++] = {end, removed_last.end};
		}
		Splice(first, it, keep, count);
	}

	template <typename Func>
	void ForEach(Func&& func) const {
		for (const auto& block: m_blocks) {
			for (const auto& interval: block) {
				func(interval.begin, interval.end);
			}
		}
	}

	[[nodiscard]] bool Intersects(uint64_t address, uint64_t size) const {
		const auto end   = End(address, size);
		const auto first = FirstEnd(address, false);
		return first.block < m_blocks.size() && At(first).begin < end;
	}

	[[nodiscard]] bool Contains(uint64_t address, uint64_t size) const {
		const auto end   = End(address, size);
		const auto first = FirstEnd(end, true);
		return first.block < m_blocks.size() && At(first).begin <= address;
	}

	template <typename Func>
	void ForEachInRange(uint64_t address, uint64_t size, Func&& func) const {
		const auto end = End(address, size);
		for (auto it = FirstEnd(address, false); it.block < m_blocks.size(); Advance(it)) {
			const auto& interval = At(it);
			if (interval.begin >= end) {
				break;
			}
			const auto begin = std::max(address, interval.begin);
			const auto last  = std::min(end, interval.end);
			if (begin < last) {
				func(begin, last);
			}
		}
	}

	// Finds the mapped range containing address, or the closest one by gap distance.
	// Used to describe unhandled guest faults; never aborts.
	[[nodiscard]] bool Nearest(uint64_t address, uint64_t* begin, uint64_t* end) const {
		if (m_blocks.empty() || begin == nullptr || end == nullptr) {
			return false;
		}
		// `next` is the first range ending after address: it contains address, or starts after it.
		const auto next     = FirstEnd(address, false);
		const bool has_next = next.block < m_blocks.size();
		if (has_next && At(next).begin <= address) {
			*begin = At(next).begin;
			*end   = At(next).end;
			return true;
		}
		const bool has_prev = !has_next || next.block > 0 || next.index > 0;
		Interval   prev {};
		if (has_prev) {
			prev = !has_next                 ? m_blocks.back().back()
			       : next.index > 0          ? m_blocks[next.block][next.index - 1]
			                                 : m_blocks[next.block - 1].back();
		}
		if (has_prev && has_next) {
			// Both gaps are strictly positive here (containment handled above).
			const auto& chosen = address - prev.end <= At(next).begin - address ? prev : At(next);
			*begin             = chosen.begin;
			*end               = chosen.end;
		} else if (has_prev) {
			*begin = prev.begin;
			*end   = prev.end;
		} else {
			*begin = At(next).begin;
			*end   = At(next).end;
		}
		return true;
	}

	[[nodiscard]] bool Empty() const { return m_blocks.empty(); }

private:
	struct Interval {
		uint64_t begin;
		uint64_t end;
	};
	using Block = std::vector<Interval>;

	// Position of an interval; block == number of blocks means past the last interval.
	struct Cursor {
		size_t block;
		size_t index;
	};

	static constexpr size_t MaxBlock = 128;

	static uint64_t End(uint64_t address, uint64_t size) {
		if (size == 0 || size > UINT64_MAX - address) {
			EXIT("invalid range-set address or size\n");
		}
		return address + size;
	}

	[[nodiscard]] const Interval& At(Cursor c) const { return m_blocks[c.block][c.index]; }

	void Advance(Cursor& c) const {
		if (++c.index == m_blocks[c.block].size()) {
			c.block++;
			c.index = 0;
		}
	}

	[[nodiscard]] Cursor Next(Cursor c) const {
		if (c.block < m_blocks.size()) {
			Advance(c);
		}
		return c;
	}

	// First interval whose end is >= x (inclusive) or > x.
	[[nodiscard]] Cursor FirstEnd(uint64_t x, bool inclusive) const {
		const auto before = [x, inclusive](uint64_t end) { return inclusive ? end < x : end <= x; };
		const auto block  = std::partition_point(m_blocks.begin(), m_blocks.end(),
		                                         [&](const Block& b) { return before(b.back().end); });
		if (block == m_blocks.end()) {
			return {m_blocks.size(), 0};
		}
		const auto interval = std::partition_point(block->begin(), block->end(),
		                                           [&](const Interval& i) { return before(i.end); });
		return {static_cast<size_t>(block - m_blocks.begin()), static_cast<size_t>(interval - block->begin())};
	}

	// Replaces the intervals from `from` up to (not including) `to` by `count` sorted intervals
	// that lie between their neighbours.
	void Splice(Cursor from, Cursor to, const Interval* insert, size_t count) {
		if (m_blocks.empty()) {
			m_blocks.emplace_back();
			from = to = {0, 0};
		} else if (from.block == m_blocks.size()) {
			from = to = {m_blocks.size() - 1, m_blocks.back().size()};
		}
		const auto b = from.block;
		auto&      block = m_blocks[b];
		if (to.block == b) {
			block.erase(block.begin() + static_cast<ptrdiff_t>(from.index),
			            block.begin() + static_cast<ptrdiff_t>(to.index));
		} else {
			block.erase(block.begin() + static_cast<ptrdiff_t>(from.index), block.end());
			if (to.block < m_blocks.size()) {
				auto& tail = m_blocks[to.block];
				tail.erase(tail.begin(), tail.begin() + static_cast<ptrdiff_t>(to.index));
			}
			m_blocks.erase(m_blocks.begin() + static_cast<ptrdiff_t>(b + 1),
			               m_blocks.begin() + static_cast<ptrdiff_t>(to.block));
		}
		block.insert(block.begin() + static_cast<ptrdiff_t>(from.index), insert, insert + count);
		// The emptied tail block, if any, is now right after b.
		if (b + 1 < m_blocks.size() && m_blocks[b + 1].empty()) {
			m_blocks.erase(m_blocks.begin() + static_cast<ptrdiff_t>(b + 1));
		}
		if (block.empty()) {
			m_blocks.erase(m_blocks.begin() + static_cast<ptrdiff_t>(b));
			return;
		}
		if (block.size() > MaxBlock) {
			const auto half = static_cast<ptrdiff_t>(block.size() / 2);
			Block      upper(block.begin() + half, block.end());
			block.resize(static_cast<size_t>(half));
			m_blocks.insert(m_blocks.begin() + static_cast<ptrdiff_t>(b + 1), std::move(upper));
			return;
		}
		// Join small neighbours so that shrinking sets do not keep many near-empty blocks.
		if (b + 1 < m_blocks.size() && m_blocks[b].size() + m_blocks[b + 1].size() <= MaxBlock / 2) {
			auto& next = m_blocks[b + 1];
			m_blocks[b].insert(m_blocks[b].end(), next.begin(), next.end());
			m_blocks.erase(m_blocks.begin() + static_cast<ptrdiff_t>(b + 1));
		}
		if (b > 0 && m_blocks[b - 1].size() + m_blocks[b].size() <= MaxBlock / 2) {
			m_blocks[b - 1].insert(m_blocks[b - 1].end(), m_blocks[b].begin(), m_blocks[b].end());
			m_blocks.erase(m_blocks.begin() + static_cast<ptrdiff_t>(b));
		}
	}

	std::vector<Block> m_blocks;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RANGESET_H_
