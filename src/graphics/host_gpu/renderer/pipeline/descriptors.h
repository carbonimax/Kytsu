#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_

#include "common/assert.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/shaderBindings.h"

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace Libs::Graphics {

struct ShaderStageRuntime;

struct TextureBinding {
	ImageId                    image_id;
	vk::ImageView              image_view = nullptr;
	TextureCache::ImageDesc    desc;
	vk::ImageLayout            layout = vk::ImageLayout::eUndefined;
	std::vector<vk::ImageView> mip_views;
	bool                       first_sample = false;
};

struct PreparedBindings {
	struct BufferSource {
		uint64_t address = 0;
		uint64_t size    = 0;
		BufferId id;
	};

	// The draw owns the immutable compiled-program/runtime-snapshot association through commit.
	const ShaderStageRuntime* runtime = nullptr;
	// Keep the resolved guest range through cache preparation; only the host buffer ID may
	// become stale and need resolving again when bindings are rebound.
	std::vector<BufferSource>             buffer_sources;
	// KYTY_BIND_MEMO_STATS (measurement): each buffer slot's previous lookups.
	struct BufferSlotStats {
		const void*                           program = nullptr;
		ShaderRecompiler::IR::DescriptorValue value;
		BufferSource                          source;
		uint64_t                              find_epoch = UINT64_MAX;
		uint64_t                              address = 0, size = 0;
		uint64_t                              bind_epoch = UINT64_MAX;
		vk::DescriptorBufferInfo              info;
		uint32_t                              offset = 0;
		uint32_t                              kind   = 0;
		bool                                  kept   = false; // a memo could store this result
	};
	std::vector<BufferSlotStats>          buffer_stats;
	// KYTY_BIND_MEMO (descriptors.cpp): each buffer slot's last lookups and what they depended on.
	struct BufferSlotMemo {
		// FindBuffers: the V# and slot metadata, the buffer-set and virtual-range generations then.
		ShaderRecompiler::IR::DescriptorValue value;
		uint32_t                              max_byte_extent = 0;
		bool                                  written = false, scalar = false;
		bool                                  find_kept = false;
		uint64_t                              find_buffers = 0, find_ranges = 0;
		BufferSource                          source;
		// RebindBuffers (plain reads): the range, buffer-set epoch and CPU-dirty epoch then. Another
		// program may use the slot next: only byte or halfword reads bind the bytes past the last
		// whole dword (StorageDeviceRange).
		bool                                  bind_kept = false, bind_subword = false;
		uint64_t                              address = 0, size = 0;
		uint64_t                              bind_buffers = 0, cpu_epoch = 0;
		const Buffer*                         buffer = nullptr;
		vk::DescriptorBufferInfo              info;
		uint32_t                              offset = 0;
	};
	std::vector<BufferSlotMemo>           buffer_memo;
	// KYTY_TEXTURE_SLOT_MEMO (descriptors.cpp): the T# of the program texture whose resolution images[i]
	// still holds, its image and the epoch of the search that found it (resource null: nothing kept).
	struct ImageSlotMemo {
		const ShaderRecompiler::IR::ImageResource* resource = nullptr;
		ShaderRecompiler::IR::DescriptorValue      value;
		ImageId                                    id;
		uint64_t                                   epoch = 0;
		// The view RebindImages got for it, and the Image::serial it belongs to (0: none).
		uint64_t                                   view_serial = 0;
		vk::ImageView                              view        = nullptr;
	};
	std::vector<ImageSlotMemo>            image_memo;
	std::vector<vk::DescriptorBufferInfo> buffers;
	std::vector<TextureBinding>           images;
	std::vector<vk::Sampler>              samplers;
	vk::DescriptorBufferInfo              gds {nullptr, 0, VK_WHOLE_SIZE};
	vk::DescriptorBufferInfo              flattened_srt;
	vk::DescriptorBufferInfo              shader_data_buffer;
	vk::DescriptorBufferInfo              shared_memory;
	std::vector<uint32_t>                 shader_data;
};

[[nodiscard]] vk::DescriptorType
NativeDescriptorType(ShaderRecompiler::IR::DescriptorBindingKind kind);
[[nodiscard]] vk::DescriptorImageInfo MakeImageInfo(const TextureBinding& texture,
                                                    uint32_t              element = 0);

template <typename T>
[[nodiscard]] T DecodeNativeDescriptor(const ShaderRecompiler::IR::DescriptorValue& value) {
	static_assert(std::is_trivially_copyable_v<T>);
	static_assert(sizeof(T) % sizeof(uint32_t) == 0);
	T result {};
	EXIT_IF(value.dword_count < sizeof(result) / sizeof(uint32_t));
	std::memcpy(&result, value.dwords.data(), sizeof(result));
	return result;
}

[[nodiscard]] bool IsSupportedDepthTextureEncoding(const ShaderTextureResource& descriptor,
                                                   bool r128 = false);
void ValidateStorageTexture(const ShaderRecompiler::IR::ImageResource& resource,
                            const ShaderTextureResource& descriptor, uint64_t size);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORS_H_
