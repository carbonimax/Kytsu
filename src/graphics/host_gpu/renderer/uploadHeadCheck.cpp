#include "graphics/host_gpu/renderer/uploadHeadCheck.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <vector>

namespace Libs::Graphics::UploadHead::Check {

namespace {

struct RecordedUse {
	VkBuffer    buffer;
	uint64_t    begin;
	uint64_t    end; // exclusive
	const char* command;
};

// Other threads record other command buffers through the same hooks: they only compare the target.
std::atomic<VkCommandBuffer> g_target {nullptr};
std::vector<RecordedUse>     g_uses; // recording thread only

PFN_vkCmdCopyBuffer           g_copy_buffer            = nullptr;
PFN_vkCmdCopyBufferToImage    g_copy_buffer_to_image   = nullptr;
PFN_vkCmdCopyImageToBuffer    g_copy_image_to_buffer   = nullptr;
PFN_vkCmdFillBuffer           g_fill_buffer            = nullptr;
PFN_vkCmdBindIndexBuffer      g_bind_index_buffer      = nullptr;
PFN_vkCmdBindVertexBuffers2   g_bind_vertex_buffers    = nullptr;
PFN_vkCmdDrawIndirect         g_draw_indirect          = nullptr;
PFN_vkCmdDrawIndexedIndirect  g_draw_indexed_indirect  = nullptr;
PFN_vkCmdDispatchIndirect     g_dispatch_indirect      = nullptr;
PFN_vkCmdPushDescriptorSetKHR g_push_descriptor_set    = nullptr;
PFN_vkUpdateDescriptorSets    g_update_descriptor_sets = nullptr;

bool IsTarget(VkCommandBuffer buffer) {
	return buffer == g_target.load(std::memory_order_relaxed);
}

void NoteUse(VkBuffer buffer, uint64_t offset, uint64_t size, const char* command) {
	if (buffer != VK_NULL_HANDLE && size != 0) {
		g_uses.push_back({buffer, offset, size == VK_WHOLE_SIZE ? UINT64_MAX : offset + size, command});
	}
}

void NoteDescriptors(uint32_t count, const VkWriteDescriptorSet* writes, const char* command) {
	for (uint32_t i = 0; i < count; i++) {
		const auto& write = writes[i];
		if (write.descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
		    write.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
			continue;
		}
		for (uint32_t j = 0; j < write.descriptorCount; j++) {
			const auto& info = write.pBufferInfo[j];
			NoteUse(info.buffer, info.offset, info.range, command);
		}
	}
}

// At least this many bytes of the buffer (no format uses less than half a byte per texel): the call does not
// give the format, so a copy of a 32-bit format is seen over its first eighth only.
void NoteImageCopies(VkBuffer buffer, uint32_t count, const VkBufferImageCopy* regions, const char* command) {
	for (uint32_t i = 0; i < count; i++) {
		const auto&    region = regions[i];
		const uint64_t row    = std::max(region.bufferRowLength, region.imageExtent.width);
		const uint64_t rows   = std::max(region.bufferImageHeight, region.imageExtent.height);
		const uint64_t slices = uint64_t {region.imageExtent.depth} * region.imageSubresource.layerCount;
		if (slices == 0 || region.imageExtent.height == 0) {
			continue;
		}
		const uint64_t texels = (slices - 1) * rows * row + (region.imageExtent.height - 1) * row +
		                        region.imageExtent.width;
		NoteUse(buffer, region.bufferOffset, std::max<uint64_t>(texels / 2, 1), command);
	}
}

VKAPI_ATTR void VKAPI_CALL CopyBuffer(VkCommandBuffer command, VkBuffer source, VkBuffer destination, uint32_t count,
                                      const VkBufferCopy* regions) {
	if (IsTarget(command)) {
		for (uint32_t i = 0; i < count; i++) {
			NoteUse(source, regions[i].srcOffset, regions[i].size, "copy source");
			NoteUse(destination, regions[i].dstOffset, regions[i].size, "copy destination");
		}
	}
	g_copy_buffer(command, source, destination, count, regions);
}

VKAPI_ATTR void VKAPI_CALL CopyBufferToImage(VkCommandBuffer command, VkBuffer source, VkImage image,
                                             VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions) {
	if (IsTarget(command)) {
		NoteImageCopies(source, count, regions, "copy to image");
	}
	g_copy_buffer_to_image(command, source, image, layout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL CopyImageToBuffer(VkCommandBuffer command, VkImage image, VkImageLayout layout,
                                             VkBuffer destination, uint32_t count, const VkBufferImageCopy* regions) {
	if (IsTarget(command)) {
		NoteImageCopies(destination, count, regions, "copy from image");
	}
	g_copy_image_to_buffer(command, image, layout, destination, count, regions);
}

VKAPI_ATTR void VKAPI_CALL FillBuffer(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                                      uint32_t value) {
	if (IsTarget(command)) {
		NoteUse(buffer, offset, size, "fill");
	}
	g_fill_buffer(command, buffer, offset, size, value);
}

VKAPI_ATTR void VKAPI_CALL BindIndexBuffer(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset,
                                           VkIndexType type) {
	if (IsTarget(command)) {
		NoteUse(buffer, offset, 1, "index buffer");
	}
	g_bind_index_buffer(command, buffer, offset, type);
}

VKAPI_ATTR void VKAPI_CALL BindVertexBuffers(VkCommandBuffer command, uint32_t first, uint32_t count,
                                             const VkBuffer* buffers, const VkDeviceSize* offsets,
                                             const VkDeviceSize* sizes, const VkDeviceSize* strides) {
	if (IsTarget(command)) {
		for (uint32_t i = 0; i < count; i++) {
			NoteUse(buffers[i], offsets[i], sizes != nullptr ? sizes[i] : 1, "vertex buffer");
		}
	}
	g_bind_vertex_buffers(command, first, count, buffers, offsets, sizes, strides);
}

VKAPI_ATTR void VKAPI_CALL DrawIndirect(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset, uint32_t count,
                                        uint32_t stride) {
	if (IsTarget(command) && count != 0) {
		NoteUse(buffer, offset, uint64_t {count - 1} * stride + sizeof(VkDrawIndirectCommand), "indirect draw");
	}
	g_draw_indirect(command, buffer, offset, count, stride);
}

VKAPI_ATTR void VKAPI_CALL DrawIndexedIndirect(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset,
                                               uint32_t count, uint32_t stride) {
	if (IsTarget(command) && count != 0) {
		NoteUse(buffer, offset, uint64_t {count - 1} * stride + sizeof(VkDrawIndexedIndirectCommand),
		        "indexed indirect draw");
	}
	g_draw_indexed_indirect(command, buffer, offset, count, stride);
}

VKAPI_ATTR void VKAPI_CALL DispatchIndirect(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset) {
	if (IsTarget(command)) {
		NoteUse(buffer, offset, sizeof(VkDispatchIndirectCommand), "indirect dispatch");
	}
	g_dispatch_indirect(command, buffer, offset);
}

VKAPI_ATTR void VKAPI_CALL PushDescriptorSet(VkCommandBuffer command, VkPipelineBindPoint bind_point,
                                             VkPipelineLayout layout, uint32_t set, uint32_t count,
                                             const VkWriteDescriptorSet* writes) {
	if (IsTarget(command)) {
		NoteDescriptors(count, writes, "shader binding");
	}
	g_push_descriptor_set(command, bind_point, layout, set, count, writes);
}

// Sets that hold buffers are written on the recording thread right before their only bind
// (RenderExecutor::CommitBindings).
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSets(VkDevice device, uint32_t count, const VkWriteDescriptorSet* writes,
                                                uint32_t copy_count, const VkCopyDescriptorSet* copies) {
	if (!IsTarget(nullptr)) {
		NoteDescriptors(count, writes, "shader binding (set)");
	}
	g_update_descriptor_sets(device, count, writes, copy_count, copies);
}

template <typename Pfn>
void Replace(Pfn& entry, Pfn& original, Pfn hook) {
	if (entry != nullptr) {
		original = entry;
		entry    = hook;
	}
}

} // namespace

void Install() {
	const char* value = std::getenv("KYTY_UPLOAD_HEAD");
	if (value == nullptr || std::atoi(value) != 2) {
		return;
	}
	auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
	Replace(d.vkCmdCopyBuffer, g_copy_buffer, &CopyBuffer);
	Replace(d.vkCmdCopyBufferToImage, g_copy_buffer_to_image, &CopyBufferToImage);
	Replace(d.vkCmdCopyImageToBuffer, g_copy_image_to_buffer, &CopyImageToBuffer);
	Replace(d.vkCmdFillBuffer, g_fill_buffer, &FillBuffer);
	Replace(d.vkCmdBindIndexBuffer, g_bind_index_buffer, &BindIndexBuffer);
	Replace(d.vkCmdBindVertexBuffers2, g_bind_vertex_buffers, &BindVertexBuffers);
	Replace(d.vkCmdDrawIndirect, g_draw_indirect, &DrawIndirect);
	Replace(d.vkCmdDrawIndexedIndirect, g_draw_indexed_indirect, &DrawIndexedIndirect);
	Replace(d.vkCmdDispatchIndirect, g_dispatch_indirect, &DispatchIndirect);
	Replace(d.vkCmdPushDescriptorSetKHR, g_push_descriptor_set, &PushDescriptorSet);
	Replace(d.vkUpdateDescriptorSets, g_update_descriptor_sets, &UpdateDescriptorSets);
}

void Begin(vk::CommandBuffer buffer) {
	g_uses.clear();
	g_target.store(static_cast<VkCommandBuffer>(buffer), std::memory_order_relaxed);
}

const char* FindUse(vk::Buffer buffer, uint64_t begin, uint64_t end) {
	const auto handle = static_cast<VkBuffer>(buffer);
	for (const auto& use: g_uses) {
		if (use.buffer == handle && begin < use.end && use.begin < end) {
			return use.command;
		}
	}
	return nullptr;
}

} // namespace Libs::Graphics::UploadHead::Check
