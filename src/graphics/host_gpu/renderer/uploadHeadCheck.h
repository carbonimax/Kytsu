#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADCHECK_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADCHECK_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>

// KYTY_UPLOAD_HEAD=2: a second, independent account of the buffer bytes the open command buffer
// uses, taken from the Vulkan calls themselves instead of the buffer cache's own notes
// (uploadHeadPolicy.h). It never claims a use that was not recorded, so an upload the log calls
// free but this one finds used is a missed note.
// Not seen: reads through device addresses (a shader that gets the page table is seen by its
// binding), vertices and indices past the first bytes when the call gives no size, uses of a
// buffer that a merge replaced (the merge's own copy is seen), copies between a buffer and an image
// past half a byte per texel (tiled images go through a shader binding, seen whole), and the first
// command buffer, begun before the scheduler is marked main.
namespace Libs::Graphics::UploadHead::Check {

// After VULKAN_HPP_DEFAULT_DISPATCHER.init(device) and CmdRecord::Install. No-op outside mode 2.
void Install();
// Recording thread, main scheduler only: a new command buffer, nothing used yet.
void Begin(vk::CommandBuffer buffer);
// Recording thread: the first recorded command that uses a byte of the range, or nullptr.
[[nodiscard]] const char* FindUse(vk::Buffer buffer, uint64_t begin, uint64_t end);

} // namespace Libs::Graphics::UploadHead::Check

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADCHECK_H_
