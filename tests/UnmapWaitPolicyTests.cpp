#include "graphics/host_gpu/renderer/unmapWaitPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace Libs::Graphics::UnmapWait;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "UnmapWaitPolicyTests: failed: %s\n", message);
		std::abort();
	}
}

State Clean(uint64_t use_tick, uint64_t current_tick) {
	State s;
	s.use_tick     = use_tick;
	s.current_tick = current_tick;
	return s;
}

} // namespace

int main() {
	// Scoped: the wait follows the use tick.
	auto d = Decide(Clean(0, 10));
	Check(d.reason == Reason::Scoped && d.wait_tick == 0, "never used: no wait");
	d = Decide(Clean(7, 10));
	Check(d.reason == Reason::Scoped && d.wait_tick == 7, "used by a submitted tick: wait for it");
	d = Decide(Clean(10, 10));
	Check(d.reason == Reason::Scoped && d.wait_tick == 10, "used by the buffer being recorded: submit and wait");
	d = Decide(Clean(12, 10));
	Check(d.reason == Reason::Scoped && d.wait_tick == 10, "a later note is clamped to the recorded tick");

	// Every state the use ticks do not cover keeps the full finish, in this order.
	d = Decide(Clean(UINT64_MAX, 10));
	Check(d.reason == Reason::Untracked && d.wait_tick == 0, "untracked range: full finish");
	auto s     = Clean(0, 10);
	s.priority = true;
	Check(Decide(s).reason == Reason::Priority, "priority operation on the range: full finish");
	s.gpu_modified = true;
	Check(Decide(s).reason == Reason::GpuModified, "GPU-written bytes: full finish");
	s.import = true;
	Check(Decide(s).reason == Reason::Import, "imported buffers: full finish");
	s.image_heap = true;
	Check(Decide(s).reason == Reason::ImageHeap, "image-heap table: full finish");
	s.texture = true;
	Check(Decide(s).reason == Reason::Texture, "image on the range: full finish");

	// Priority-operation ranges: [begin, end), the default covers everything, an empty one nothing.
	Check(Overlaps(0, UINT64_MAX, 0x10000, 0x4000), "unknown range overlaps");
	Check(!Overlaps(0, 0, 0x10000, 0x4000), "empty range never overlaps");
	Check(!Overlaps(0x14000, 0x14000, 0x14000, 0x10), "empty range at the address never overlaps");
	Check(Overlaps(0x10000, 0x10004, 0x10000, 0x4000), "label at the start overlaps");
	Check(Overlaps(0x13ffc, 0x14000, 0x10000, 0x4000), "label at the last bytes overlaps");
	Check(!Overlaps(0x14000, 0x14008, 0x10000, 0x4000), "label right after does not overlap");
	Check(!Overlaps(0xf000, 0x10000, 0x10000, 0x4000), "range right before does not overlap");
	Check(!Overlaps(0x10000, 0x20000, 0x10000, 0), "empty query never overlaps");

	std::printf("UnmapWaitPolicyTests: ok\n");
	return 0;
}
