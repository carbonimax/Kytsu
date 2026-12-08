#include "graphics/host_gpu/rangeSet.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>
#include <vector>

using Libs::Graphics::RangeSet;

namespace {

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "RangeSetTests: failed: %s\n", message);
		std::abort();
	}
}

using Pairs = std::vector<std::pair<uint64_t, uint64_t>>;

size_t g_most_intervals = 0;

// The previous implementation (a std::map of begin -> end), kept as the reference.
class ReferenceRangeSet {
public:
	void Add(uint64_t address, uint64_t size) {
		const auto end = address + size;
		auto       it  = m_ranges.lower_bound(address);
		if (it != m_ranges.begin() && std::prev(it)->second >= address) {
			it = std::prev(it);
		}
		if (it == m_ranges.end() || it->first > address) {
			it = m_ranges.emplace_hint(it, address, end);
		} else {
			if (it->second >= end) {
				return;
			}
			it->second = end;
		}
		auto next = std::next(it);
		while (next != m_ranges.end() && next->first <= it->second) {
			it->second = std::max(it->second, next->second);
			next       = m_ranges.erase(next);
		}
	}

	void Subtract(uint64_t address, uint64_t size) {
		const auto end = address + size;
		auto       it  = m_ranges.lower_bound(address);
		if (it != m_ranges.begin() && std::prev(it)->second > address) {
			it = std::prev(it);
		}
		while (it != m_ranges.end() && it->first < end) {
			const auto begin = it->first;
			const auto last  = it->second;
			it               = m_ranges.erase(it);
			if (begin < address) {
				m_ranges.emplace(begin, address);
			}
			if (last > end) {
				m_ranges.emplace(end, last);
				break;
			}
		}
	}

	[[nodiscard]] Pairs All() const { return {m_ranges.begin(), m_ranges.end()}; }

	[[nodiscard]] bool Intersects(uint64_t address, uint64_t size) const {
		const auto end = address + size;
		auto       it  = m_ranges.lower_bound(address);
		if (it != m_ranges.begin() && std::prev(it)->second > address) {
			return true;
		}
		return it != m_ranges.end() && it->first < end;
	}

	[[nodiscard]] bool Contains(uint64_t address, uint64_t size) const {
		const auto end = address + size;
		auto       it  = m_ranges.upper_bound(address);
		if (it == m_ranges.begin()) {
			return false;
		}
		--it;
		return it->first <= address && it->second >= end;
	}

	[[nodiscard]] Pairs InRange(uint64_t address, uint64_t size) const {
		const auto end = address + size;
		Pairs      out;
		auto       it = m_ranges.upper_bound(address);
		if (it != m_ranges.begin()) {
			--it;
		}
		for (; it != m_ranges.end() && it->first < end; ++it) {
			const auto begin = std::max(address, it->first);
			const auto last  = std::min(end, it->second);
			if (begin < last) {
				out.emplace_back(begin, last);
			}
		}
		return out;
	}

	[[nodiscard]] bool Nearest(uint64_t address, uint64_t* begin, uint64_t* end) const {
		if (m_ranges.empty() || begin == nullptr || end == nullptr) {
			return false;
		}
		auto it = m_ranges.upper_bound(address);
		if (it != m_ranges.begin()) {
			const auto prev = std::prev(it);
			if (prev->first <= address && address < prev->second) {
				*begin = prev->first;
				*end   = prev->second;
				return true;
			}
		}
		const bool has_prev = it != m_ranges.begin();
		const bool has_next = it != m_ranges.end();
		if (has_prev && has_next) {
			const auto prev = std::prev(it);
			if (address - prev->second <= it->first - address) {
				*begin = prev->first;
				*end   = prev->second;
			} else {
				*begin = it->first;
				*end   = it->second;
			}
		} else if (has_prev) {
			const auto prev = std::prev(it);
			*begin          = prev->first;
			*end            = prev->second;
		} else {
			*begin = it->first;
			*end   = it->second;
		}
		return true;
	}

	[[nodiscard]] bool Empty() const { return m_ranges.empty(); }

private:
	std::map<uint64_t, uint64_t> m_ranges;
};

Pairs All(const RangeSet& set) {
	Pairs out;
	set.ForEach([&](uint64_t b, uint64_t e) { out.emplace_back(b, e); });
	return out;
}

Pairs InRange(const RangeSet& set, uint64_t address, uint64_t size) {
	Pairs out;
	set.ForEachInRange(address, size, [&](uint64_t b, uint64_t e) { out.emplace_back(b, e); });
	return out;
}

struct Random {
	uint64_t state = 0x2545f4914f6cdd1dull;
	uint64_t operator()() {
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		return state;
	}
};

// `units` positions, intervals of 1..`max_size`, so that the set holds from a few to thousands of
// intervals (several blocks); `add_percent` steers the size.
void RunAgainstReference(uint64_t units, uint64_t max_size, uint64_t add_percent, int steps, uint64_t base) {
	Random          next;
	RangeSet        set;
	ReferenceRangeSet reference;
	for (int step = 0; step < steps; step++) {
		const uint64_t begin = base + next() % units;
		const uint64_t size  = 1 + next() % max_size;
		if (next() % 100 < add_percent) {
			set.Add(begin, size);
			reference.Add(begin, size);
		} else {
			set.Subtract(begin, size);
			reference.Subtract(begin, size);
		}
		if (step % 64 == 0 || units < 100) {
			Check(All(set) == reference.All(), "intervals differ from the reference");
			g_most_intervals = std::max(g_most_intervals, reference.All().size());
			Check(set.Empty() == reference.Empty(), "emptiness differs from the reference");
		}
		for (int q = 0; q < 4; q++) {
			const uint64_t qb = base + next() % (units + max_size);
			const uint64_t qs = 1 + next() % (2 * max_size);
			Check(set.Contains(qb, qs) == reference.Contains(qb, qs), "Contains differs from the reference");
			Check(set.Intersects(qb, qs) == reference.Intersects(qb, qs),
			      "Intersects differs from the reference");
			Check(InRange(set, qb, qs) == reference.InRange(qb, qs), "ForEachInRange differs from the reference");
			uint64_t b1 = 1, e1 = 1, b2 = 2, e2 = 2;
			const bool f1 = set.Nearest(qb, &b1, &e1);
			const bool f2 = reference.Nearest(qb, &b2, &e2);
			Check(f1 == f2 && (!f1 || (b1 == b2 && e1 == e2)), "Nearest differs from the reference");
		}
		if (next() % 4096 == 0) {
			set.Subtract(base, units + max_size + 1);
			reference.Subtract(base, units + max_size + 1);
		}
	}
	Check(All(set) == reference.All(), "final intervals differ from the reference");
}

void TestBasics() {
	RangeSet set;
	Check(set.Empty() && All(set).empty(), "a new set was not empty");
	Check(!set.Contains(0x10, 1) && !set.Intersects(0x10, 1), "an empty set answered a query");
	set.Add(0x1000, 0x80);
	set.Add(0x1080, 0x80); // touches: merges
	set.Add(0x1200, 0x40);
	Check(All(set) == (Pairs {{0x1000, 0x1100}, {0x1200, 0x1240}}), "touching intervals were not merged");
	set.Add(0x1010, 0x20); // already covered
	Check(All(set) == (Pairs {{0x1000, 0x1100}, {0x1200, 0x1240}}), "a covered add changed the set");
	set.Subtract(0x1040, 0x20);
	Check(All(set) == (Pairs {{0x1000, 0x1040}, {0x1060, 0x1100}, {0x1200, 0x1240}}),
	      "a middle subtraction did not split the interval");
	set.Subtract(0x0, 0x10000);
	Check(set.Empty(), "subtracting everything did not empty the set");
	uint64_t begin = 0, end = 0;
	Check(!set.Nearest(0x1000, &begin, &end) && !set.Nearest(0x1000, nullptr, &end),
	      "an empty set found a nearest range");
}

// Copies and moves keep the intervals (the cache holds sets in arrays and returns them by value).
void TestCopyAndMove() {
	RangeSet set;
	for (uint64_t i = 0; i < 1000; i++) {
		set.Add(i * 16, 8);
	}
	const auto all = All(set);
	RangeSet   copy = set;
	set.Add(0, 100000);
	Check(All(copy) == all, "a copy followed a change of its source");
	RangeSet moved = std::move(copy);
	Check(All(moved) == all, "a moved set lost its intervals");
}

} // namespace

int main() {
	TestBasics();
	TestCopyAndMove();
	// Few intervals, dense: merges and splits.
	RunAgainstReference(512, 24, 75, 20000, 0x40000);
	// Thousands of intervals: many blocks, joins and splits at block borders.
	RunAgainstReference(60000, 8, 70, 60000, 0x7000000000ull);
	// Mostly adds then mostly subtractions: grows past several blocks and shrinks back.
	RunAgainstReference(40000, 6, 92, 40000, 0x1000);
	RunAgainstReference(40000, 400, 30, 40000, 0x1000);
	// Large intervals that span several blocks at once.
	RunAgainstReference(100000, 20000, 50, 20000, 0x200000);
	// Addresses near the top of the range.
	RunAgainstReference(4096, 64, 60, 20000, UINT64_MAX - 4096 - 256);
	// The runs must have grown past many blocks (128 intervals each) for the block code to be tested.
	Check(g_most_intervals > 128 * 8, "the random runs never held enough intervals to fill several blocks");
	std::printf("RangeSetTests: ok (most intervals held: %zu)\n", g_most_intervals);
	return 0;
}
