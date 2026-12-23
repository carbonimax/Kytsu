#include "graphics/host_gpu/renderer/cache/imagePresence.h"

#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

using Libs::Graphics::ImagePresence;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "ImagePresenceTests: failed: %s\n", message);
		std::abort();
	}
}

void TestRanges() {
	constexpr uint64_t block = uint64_t {1} << ImagePresence::kBlockBits;
	ImagePresence      images;
	Check(!images.MayHold(0, block), "an empty cache holds an image");
	images.Add(3 * block + 100, 2 * block);
	Check(!images.MayHold(2 * block, block), "the block before the image is held");
	Check(images.MayHold(3 * block, 1) && images.MayHold(4 * block, 1) && images.MayHold(5 * block, 1),
	      "a block of the image is not held");
	Check(!images.MayHold(6 * block, block), "the block after the image is held");
	Check(images.MayHold(0, 4 * block), "a range that ends inside the image is not held");
	Check(images.MayHold((ImagePresence::kBlocks + 3) * block, 1), "a shared counter answered no image");
	images.Add(4 * block, 1);
	images.Remove(3 * block + 100, 2 * block);
	Check(images.MayHold(4 * block, 1) && !images.MayHold(3 * block, 1), "removal dropped another image");
	images.Remove(4 * block, 1);
	Check(!images.MayHold(0, ImagePresence::kMaxQuery), "a removed image is still held");
	Check(images.MayHold(0, ImagePresence::kMaxQuery + 1) && images.MayHold(0, 0),
	      "a range the counters do not answer for was skipped");
}

// A writer that finds no image and an image that then reads old bytes would be a lost write.
void TestWriteAgainstRegistration() {
	constexpr int    rounds = 50'000;
	ImagePresence    images;
	std::atomic<int> guest {0};
	int              seen = 0;
	bool             held = false;
	int              lost = 0;
	std::barrier     round(2);
	std::thread      writer([&] {
        for (int i = 1; i <= rounds; i++) {
            round.arrive_and_wait();
            guest.store(i, std::memory_order_relaxed);
            held = images.MayHold(0, 1);
            round.arrive_and_wait();
        }
    });
	for (int i = 1; i <= rounds; i++) {
		round.arrive_and_wait();
		images.Add(0, 1);
		seen = guest.load(std::memory_order_relaxed);
		round.arrive_and_wait();
		lost += !held && seen != i;
		images.Remove(0, 1);
	}
	writer.join();
	Check(lost == 0, "a guest write was seen neither by the new image nor by the invalidation");
}

} // namespace

int main() {
	TestRanges();
	TestWriteAgainstRegistration();
	std::puts("ImagePresenceTests: all cases passed");
	return 0;
}
