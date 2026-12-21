#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERDRAW_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERDRAW_H_

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Libs::Graphics {
namespace HW {
class Context;
}
class CommandBuffer;
class RenderContext;
class TextureCache;
struct GuestRange;
namespace ShaderRecompiler::IR {
struct DescriptorValue;
struct ImageResource;
}
namespace PerfStats {
enum class Counter : uint32_t;
}
struct DrawAutoArgs;
struct DrawIndexArgs;
const char* GuestEliminateFastClearReason(const HW::Context& context,const DrawAutoArgs& args) noexcept;
const char* GuestDepthTargetReason(const HW::Context& context) noexcept;
const char* GuestDrawDepthReason(const HW::Context& context) noexcept;
// Biased indexed draws: why the guest index range cannot be leased and copied, or nullptr.
const char* GuestIndexRangeReason(uint64_t address,uint32_t count,uint32_t index_type) noexcept;
[[nodiscard]] bool GuestMeshSinglePointIndexSupported(const DrawIndexArgs& args) noexcept;
[[nodiscard]] bool GuestPixelDrawWriteBufferSupported(std::size_t index,const ShaderRecompiler::IR::DescriptorValue& value) noexcept;
[[nodiscard]] bool GuestPixelDrawWriteImageSupported(std::size_t index,const ShaderRecompiler::IR::ImageResource& image,const ShaderRecompiler::IR::DescriptorValue& value) noexcept;

struct ShaderVertexInputInfo;

// Host vertex and instance offsets of a draw. first_vertex/first_instance are the bases of a
// CPU-decoded indirect record, which the packet also writes to the shader's user SGPRs.
[[nodiscard]] std::pair<int32_t, uint32_t>
ResolveDrawOffsets(uint32_t index_offset, const ShaderVertexInputInfo& vs_input_info,
                   int32_t first_vertex = 0, uint32_t first_instance = 0);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERDRAW_H_
