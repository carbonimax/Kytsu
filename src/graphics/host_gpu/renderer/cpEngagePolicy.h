#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPENGAGEPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPENGAGEPOLICY_H_

#include <cstdint>

namespace Libs::Graphics::CpPipeline {

// Default of the four slow-frame switches (KYTY_CP_PIPELINE_MIN_FRAME_MS, KYTY_CP_RECORD_MIN_FRAME_MS,
// KYTY_IDLE_SUBMIT_MIN_FRAME_MS, KYTY_MESH_INDIRECT_GPU_MIN_FRAME_MS): the smoothed presented interval
// from which they run. Above the 60 Hz interval (16.7 ms): hitches there turn them on for ~1 % of frames.
// At 25 ms a CPU-bound scene that they bring to ~24 ms switched them off, ran ~11 ms slower frames and
// switched them back on.
inline constexpr uint64_t SlowFrameUs = 19'000;

// Whether the pipelined command processor queues draws (Engaged): while presented frames are at least
// `min_frame_us` apart on average, or, `stall_us` != 0, once the frame being built has lasted
// `stall_us` since the last present. The average only moves at a present, so during a long frame
// (a level load creating pipelines one by one) it still reads the fast frames before it.
// `since_present_us` 0: nothing presented yet.
[[nodiscard]] constexpr bool EngagedFor(uint64_t recent_frame_us, uint64_t since_present_us,
                                        uint64_t min_frame_us, uint64_t stall_us) noexcept {
	return recent_frame_us >= min_frame_us || (stall_us != 0 && since_present_us >= stall_us);
}

// The front waits for a free slot: `queued` records reach `slots`, or `stall_slots` while `stalled()`.
// `stalled()` (a clock read) only runs once `slots` is reached.
template <typename StalledFn>
[[nodiscard]] constexpr bool QueueFull(uint64_t queued, uint64_t slots, uint64_t stall_slots, StalledFn&& stalled) {
	return queued >= slots && (queued >= stall_slots || !stalled());
}

} // namespace Libs::Graphics::CpPipeline

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPENGAGEPOLICY_H_
