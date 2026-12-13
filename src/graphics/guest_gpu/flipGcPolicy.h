#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_FLIPGCPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_FLIPGCPOLICY_H_

#include <utility>

namespace Libs::Graphics {

// The texture, buffer and image-heap caches age at guest suspend points only, so a game that
// (almost) never reaches one never frees anything and runs out of GPU memory. A flip with no
// suspend point since the previous flip then marks the frame boundary, and the caches age once the
// submission holding it is done. Games with a suspend point every frame are unchanged. GPU thread.
// Adapted from sachin1024-92 8418dc7ba (Chokri Hammedi).
struct FlipGcPolicy {
	bool suspend_since_flip = true; // the first flip of a launch does not count
	bool pending            = false;

	void SuspendPoint() {
		suspend_since_flip = true;
		pending            = false;
	}
	// True when this flip had no suspend point since the previous one.
	bool Flip() {
		const bool without_suspend = !suspend_since_flip;
		pending |= without_suspend;
		suspend_since_flip = false;
		return without_suspend;
	}
	// After a completed submission: true once per flip that should age the caches.
	bool Take() { return std::exchange(pending, false); }
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_GUEST_GPU_FLIPGCPOLICY_H_
