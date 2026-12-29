#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERS_H_

#include "graphics/host_gpu/gpuMarkerRing.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <cstdint>
#include <string>
#include <vk_mem_alloc.h>

// KYTY_GPU_MARKERS=1 (default off, needs VK_AMD_buffer_marker): the GPU writes a number to host memory
// before and after each draw, dispatch and helper pass, so a device loss can name the commands it had
// started and not finished. VK_EXT_device_fault says nothing about a shader that never ends.
// Copies, clears, DLSS and the readback queue are not marked.
namespace Libs::Graphics::GpuMarkers {

// Presentation records and submits on its own thread: with shared numbers, a higher one could run first.
enum class Stream : uint32_t { Render, Present, Count };

inline bool g_enabled = false; // set while no other thread records

[[nodiscard]] bool Requested();
void               Init(VmaAllocator allocator, bool extension_enabled);
void               Shutdown();
// The command buffer a stream records from now on; marks on any other one are ignored.
void               SetCommandBuffer(Stream stream, vk::CommandBuffer command, uint64_t tick);
// The commands the GPU started and did not finish, for a lost device.
[[nodiscard]] std::string Report();

// Marks what is recorded during its lifetime: Mark(command, "tile copy")->dispatch(x, y, 1);
class Mark {
public:
	Mark(vk::CommandBuffer command, const char* kind, const Shaders& shaders = {}): m_command(command) {
		if (g_enabled) [[unlikely]] {
			Begin(kind, shaders);
		}
	}
	~Mark() {
		if (m_stream != Stream::Count) [[unlikely]] {
			End();
		}
	}
	Mark(const Mark&)            = delete;
	Mark& operator=(const Mark&) = delete;

	const vk::CommandBuffer* operator->() const { return &m_command; }

private:
	void Begin(const char* kind, const Shaders& shaders);
	void End() const;

	vk::CommandBuffer m_command;
	Stream            m_stream = Stream::Count;
	uint32_t          m_id     = 0;
};

} // namespace Libs::Graphics::GpuMarkers

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERS_H_ */
