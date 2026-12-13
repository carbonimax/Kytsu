#include "graphics/guest_gpu/flipGcPolicy.h"
#include "graphics/host_gpu/renderer/cache/bufferCachePolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {

using namespace Libs::Graphics::BufferCachePolicy;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "BufferCachePolicyTests: failed: %s\n", message);
		std::abort();
	}
}

void TestPlanGc() {
	constexpr uint64_t trigger = 100;
	constexpr uint64_t critical = 200;
	// Idle collection off: nothing below the trigger, the old ages above it.
	Check(PlanGc(50, trigger, critical, 1000, 0) == GcPass {}, "off below trigger");
	Check(PlanGc(150, trigger, critical, 1000, 0) == GcPass {true, false, 160}, "over trigger: 160 frames");
	Check(PlanGc(250, trigger, critical, 1000, 0) == GcPass {true, true, 80}, "over critical: 80 frames");
	Check(PlanGc(150, trigger, critical, 100, 0) == GcPass {true, false, 100}, "early frames: age capped by tick");
	// Idle collection on: below the trigger, never aggressive, the idle age once that many frames ran.
	Check(PlanGc(50, trigger, critical, 60, 60) == GcPass {}, "not before idle_frames ran");
	Check(PlanGc(50, trigger, critical, 61, 60) == GcPass {true, false, 60, true}, "idle pass below trigger");
	Check(PlanGc(150, trigger, critical, 1000, 60) == GcPass {true, false, 160}, "over trigger keeps 160");
	Check(PlanGc(250, trigger, critical, 1000, 60) == GcPass {true, true, 80}, "over critical keeps 80");
	static_assert(PlanGc(50, trigger, critical, 61, 60).age == 60);
	// Buffers read through the BDA page table: kept by idle passes, taken under pressure.
	Check(!Collectable(PlanGc(50, trigger, critical, 61, 60), true), "idle pass keeps BDA-read buffer");
	Check(Collectable(PlanGc(50, trigger, critical, 61, 60), false), "idle pass takes other buffers");
	Check(Collectable(PlanGc(150, trigger, critical, 1000, 60), true), "pressure pass takes BDA-read buffer");
	Check(Collectable(PlanGc(250, trigger, critical, 1000, 60), true), "critical pass takes BDA-read buffer");
	Check(Collectable(PlanGc(150, trigger, critical, 1000, 0), true), "idle off: pressure unchanged");
}

void TestPendingRanges() {
	PendingRanges queue;
	Check(!queue.Pending(), "starts empty");
	Check(queue.Take().Empty(), "empty take");
	queue.Add(0x1000, 0x1000);
	queue.Add(0x3000, 0x1000);
	Check(queue.Pending(), "add sets pending");
	const auto taken = queue.Take();
	Check(!queue.Pending(), "take clears pending");
	Check(taken.Contains(0x1000, 0x1000) && taken.Contains(0x3000, 0x1000) && !taken.Contains(0x2000, 1),
	      "take returns what was added");
	Check(queue.Take().Empty(), "second take is empty");

	// Ranges added by other threads are never lost: every one is taken by some Take.
	constexpr int writers = 4;
	constexpr int per     = 2000;
	std::vector<std::thread> threads;
	for (int w = 0; w < writers; ++w) {
		threads.emplace_back([&, w] {
			for (int i = 0; i < per; ++i) queue.Add(uint64_t(w * per + i) * 0x2000, 0x1000);
		});
	}
	Libs::Graphics::RangeSet all;
	const auto drain = [&] {
		if (!queue.Pending()) return;
		queue.Take().ForEach([&](uint64_t begin, uint64_t end) { all.Add(begin, end - begin); });
	};
	for (int spin = 0; spin < 100000; ++spin) drain();
	for (auto& thread: threads) thread.join();
	drain();
	for (int k = 0; k < writers * per; ++k) {
		Check(all.Contains(uint64_t(k) * 0x2000, 0x1000), "every queued range is taken");
	}
	Check(!queue.Pending(), "drained");
}

// Flips age the caches only when no suspend point came since the previous flip.
void TestFlipGc() {
	Libs::Graphics::FlipGcPolicy policy;
	Check(!policy.Flip() && !policy.Take(), "first flip of a launch does not age");
	policy.SuspendPoint();
	Check(!policy.Flip() && !policy.Take(), "suspend point every frame: never ages at flips");
	Check(policy.Flip(), "flip without a suspend point counts");
	Check(policy.Take() && !policy.Take(), "ages once per such flip");
	Check(policy.Flip(), "second flip without a suspend point counts");
	policy.SuspendPoint();
	Check(!policy.Take(), "a suspend point before the list is done ages there instead");
}
} // namespace

int main() {
	TestPlanGc();
	TestPendingRanges();
	TestFlipGc();
	std::printf("BufferCachePolicyTests: ok\n");
	return 0;
}
