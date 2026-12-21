#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWAITPROBE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWAITPROBE_H_

#include <string_view>

namespace Libs::Graphics::GpuWaitProbe {

[[nodiscard]] inline bool CaptureRetireSite(std::string_view site) noexcept {
	return site == "preparation.timeline_pending" || site == "preparation.older_fence_reaped" || site == "preparation.fence_pending";
}

} // namespace Libs::Graphics::GpuWaitProbe

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_GPUWAITPROBE_H_
