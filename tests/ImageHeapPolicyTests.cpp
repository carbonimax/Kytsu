#include "graphics/host_gpu/renderer/pipeline/imageHeapPolicy.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

namespace {

using namespace Libs::Graphics::ImageHeapPolicy;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "ImageHeapPolicyTests: failed: %s\n", message);
		std::abort();
	}
}

struct Change {
	uint64_t serial;
};

// The heap side of the index: each element selects an image serial (0 = none) while refs != 0.
struct Element {
	uint32_t refs   = 0;
	uint64_t serial = 0;
};

// The full scan SerialIndex replaces: ascending elements whose live serial is in `changes`.
std::vector<uint32_t> Scan(const std::vector<Element>& elements, const std::vector<Change>& changes) {
	std::vector<uint32_t> result;
	for (uint32_t index = 1; index < elements.size(); ++index) {
		const auto& element = elements[index];
		if (element.refs != 0u && element.serial != 0u &&
		    std::ranges::any_of(changes, [&](const Change& c) { return c.serial == element.serial; })) {
			result.push_back(index);
		}
	}
	return result;
}

void TestSerialIndexMatchesScan() {
	std::mt19937         random(1234);
	std::vector<Element> elements(64);
	SerialIndex          index;
	const auto selects = [&](uint32_t at, uint64_t serial) {
		return elements[at].refs != 0u && elements[at].serial == serial;
	};
	for (int step = 0; step < 20000; ++step) {
		const auto at = 1u + random() % (elements.size() - 1);
		auto&      element = elements[at];
		switch (random() % 4) {
			case 0: // bind (ImageHeap::Rebind of a pending element)
				if (element.refs == 0u) {
					element.refs   = 1;
					element.serial = 1u + random() % 16;
					index.Add(element.serial, at);
				}
				break;
			case 1: // release (ImageHeap::Release)
				if (element.refs != 0u) {
					index.Remove(element.serial, at);
					element = {};
				}
				break;
			case 2: // reuse without release: a stale entry stays listed and must be filtered out
				if (element.refs != 0u) {
					element.serial = 1u + random() % 16;
					index.Add(element.serial, at);
				}
				break;
			default: break;
		}
		std::vector<Change> changes;
		for (int k = random() % 4; k > 0; --k) changes.push_back({1u + random() % 18});
		std::ranges::sort(changes, {}, &Change::serial);
		Check(index.Collect(changes, selects) == Scan(elements, changes), "serial index visits what the scan visits");
	}
	Check(index.Collect(std::vector<Change> {}, selects).empty(), "no change visits nothing");
}

void TestWatchedRanges() {
	WatchedRanges watched;
	const auto    start = watched.Generation();
	watched.Touch(0x1000, 0x100);
	Check(watched.Generation() == start, "nothing watched: no move");
	watched.Watch(0x2000, 0);
	watched.Touch(0x2000, 0x100);
	Check(watched.Generation() == start, "empty watch ignored");
	watched.Watch(0x2000, 0x100);
	watched.Touch(0x1000, 0x1000);
	Check(watched.Generation() == start, "touch next to the range: no move");
	watched.Touch(0x20f0, 0x20);
	Check(watched.Generation() == start + 1, "overlapping touch moves");
	watched.Touch(0x1f00, 0x400);
	Check(watched.Generation() == start + 2, "covering touch moves");
}

void TestDccGate() {
	DccGate gate;
	Check(gate.ShouldRetry(true, false, {1, 1}), "first pass runs");
	Check(!gate.ShouldRetry(true, false, {1, 1}), "same state skips");
	Check(gate.ShouldRetry(true, true, {1, 1}), "a stale element runs");
	Check(gate.ShouldRetry(true, false, {2, 1}), "metadata generation change runs");
	Check(!gate.ShouldRetry(true, false, {2, 1}), "then skips");
	Check(gate.ShouldRetry(true, false, {2, 2}), "new image runs");
	Check(gate.ShouldRetry(false, false, {2, 2}), "disabled always runs");
}

} // namespace

int main() {
	TestSerialIndexMatchesScan();
	TestWatchedRanges();
	TestDccGate();
	std::printf("ImageHeapPolicyTests: ok\n");
	return 0;
}
