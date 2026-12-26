#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MESHINDIRECTPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MESHINDIRECTPOLICY_H_

#include <cstdint>
#include <cstring>

// Whether an indirect mesh-emulated draw over records reads them on the GPU, from a task shader,
// instead of the CPU waiting for the records and drawing each one
// (CommandProcessor::DrawIndirectMulti). KYTY_MESH_INDIRECT_GPU=1: always; any other value: never;
// unset: while presented frames are at least KYTY_MESH_INDIRECT_GPU_MIN_FRAME_MS (default 19)
// apart on average. A slow game is held back by the command processor, which the task shader
// spares the wait; at the display rate the task shader's GPU work (one workgroup per record) costs
// frames instead.
namespace Libs::Graphics::MeshIndirect {

enum class Mode : uint8_t {
	Auto,
	Always,
	Never,
};

inline Mode ParseMode(const char* value) {
	if (value == nullptr) {
		return Mode::Auto;
	}
	return std::strcmp(value, "1") == 0 ? Mode::Always : Mode::Never;
}

constexpr bool GpuDue(Mode mode, uint64_t recent_frame_us, uint64_t min_frame_us) {
	return mode == Mode::Always || (mode == Mode::Auto && recent_frame_us >= min_frame_us);
}

} // namespace Libs::Graphics::MeshIndirect

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MESHINDIRECTPOLICY_H_ */
