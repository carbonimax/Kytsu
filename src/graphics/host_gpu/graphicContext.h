#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/vulkanCommon.h" // IWYU pragma: export

#include <algorithm>
#include <map>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>
#include <vk_mem_alloc.h>

namespace Libs::Graphics {

struct VulkanImage;

inline constexpr uint32_t VULKAN_TARGET_API_VERSION = VK_API_VERSION_1_3;

struct GraphicContext {
	vk::Instance                       instance                              = nullptr;
	vk::DebugUtilsMessengerEXT         debug_messenger                       = nullptr;
	vk::PhysicalDevice                 physical_device                       = nullptr;
	vk::PhysicalDeviceProperties       physical_device_properties            = {};
	vk::PhysicalDeviceMemoryProperties physical_device_memory_properties     = {};
	vk::Device                         device                                = nullptr;
	VmaAllocator                       allocator                             = nullptr;
	bool                               memory_budget_ext_enabled             = false;
	// VK_EXT_device_fault deviceFault (KYTY_DEVICE_FAULT, default on when offered).
	bool                               device_fault_enabled                  = false;
	bool                               null_descriptor_enabled               = false;
	bool                               compute_subgroup_size_control_enabled = false;
	bool                               fill_mode_non_solid_enabled           = false;
	bool                               shader_image_int64_atomics_enabled    = false;
	bool                                      shader_buffer_int64_atomics_enabled   = false;
	// shaderSharedInt64Atomics with the explicit layout its variables need.
	bool                                      shader_shared_int64_atomics_enabled   = false;
	bool                                      shader_cull_distance_enabled          = false;
	bool                                      image_view_min_lod_enabled            = false;
	bool                                      shader_resource_min_lod_enabled       = false;
	// bool fp64_denorm_preserve = false; // Temporarily disabled.
	// Layout extension only: a sampled depth target is rendered in the feedback-loop layout and the
	// loop is chosen per pipeline (VK_PIPELINE_CREATE_DEPTH_STENCIL_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT).
	bool                               attachment_feedback_loop_enabled      = false;
	// Also VK_EXT_attachment_feedback_loop_dynamic_state: the loop is toggled per draw instead.
	bool                               attachment_feedback_loop_dynamic      = false;
	bool                               provoking_vertex_last_enabled         = false;
	bool                               maintenance8_enabled                  = false;
	// Pipeline creations may fail instead of compiling (KYTY_PIPELINE_PROBE_THREADS).
	bool                               pipeline_cache_control_enabled        = false;
	bool                               denorm_preserve_f32                   = false;
	bool                               f16_rte_native                        = false;
	bool                               dpp_row_xor                           = false;
	bool                               dpp_quad_ops                          = false;
	bool                               exec_branches                         = false;
	bool                               bary_interp_once                      = false;
	bool                               fence_joins_workgroup                 = false;
	// Stencil image -> image copies into attachment images are lost (ResolveStencilCopyViaBuffer).
	bool                               stencil_copy_via_buffer               = false;
	bool                               stencil_export_enabled                = false;
	bool                               ray_query_enabled                     = false;
	bool                               early_and_late_fragment_tests_enabled = false;
	bool                               r8_srgb_views                         = false;
	bool                               r8g8_srgb_views                       = false;
	bool                               r4g4b4a4_render_targets               = false;
	bool                               conditional_rendering_enabled         = false;
	bool                               sampler_filter_minmax_enabled         = false;
	bool                               occlusion_queries_enabled             = false;
	bool                               occlusion_query_precise_enabled       = false;
	// Host query reset and calibrated timestamps, enabled for KYTY_GPU_CLOCK=host only.
	bool                               host_gpu_clock_enabled                = false;
	bool                               supports_block_texel_view              = false;
	// VK_EXT_shader_float8 shaderFloat8, enabled for FSR only (FSR 4 then runs natively).
	bool                               shader_float8_enabled                 = false;
	bool                                      mesh_shader_enabled                   = false;
	// shaderDrawParameters, for patched-offset indirect draws from GPU-read records
	// (KYTY_INDIRECT_DRAW_GPU).
	bool                                      draw_parameters_enabled               = false;
	// Task shaders, for indirect mesh draws from GPU-read records (KYTY_MESH_INDIRECT_GPU).
	bool                                      task_shader_enabled                   = false;
	vk::PhysicalDeviceMeshShaderPropertiesEXT mesh_shader_properties                = {};
	uint32_t                           subgroup_size                         = 0;
	bool                               vertex_subgroups_supported            = false;
	uint32_t                           min_subgroup_size                     = 0;
	uint32_t                           max_subgroup_size                     = 0;
	uint32_t                           max_push_descriptors                  = 0;
	// min(maxBufferSize, maxMemoryAllocationSize): the largest host buffer (2 GiB on AMD).
	vk::DeviceSize                     max_buffer_size = ~vk::DeviceSize {0};
	bool                                      device_address_destruction_waits_for_queue = false;
	bool                                      release_waits_for_submission_fence = false;
	// KYTY_MEM_IMPORT=1 with KYTY_EOP_AT_GPU=1 and VK_EXT_external_memory_host: buffer-cache buffers
	// over contiguous direct memory are bound to the imported backing alias (BufferCache).
	bool                                      host_memory_import_enabled = false;
	bool                                      guest_compute_read_import = false;
	uint64_t                                  host_import_alignment      = 0;
	uint32_t                           device_clock_period_ps                = 0;
	bool                               subgroup_clock                        = false;
	// KYTY_BOUNDS_MODE: storage buffer bounds (Spirv::StorageBounds: 0 shader, 1 select, 2 device),
	// robustStorageBufferAccessSizeAlignment, and with mode 2 the verify counters (host-mapped).
	uint8_t                            storage_bounds                        = 0;
	uint32_t                           storage_bounds_alignment              = 4;
	bool                               storage_bounds_verify                 = false;
	uint64_t                           storage_bounds_verify_address         = 0;
	const volatile uint32_t*           storage_bounds_verify_counters        = nullptr;
	VkBuffer                           storage_bounds_verify_buffer          = VK_NULL_HANDLE;
	VmaAllocation                      storage_bounds_verify_allocation      = nullptr;
	vk::DescriptorSetLayout            image_heap_layout                     = nullptr;
	vk::ShaderStageFlags               required_subgroup_size_stages         = {};
	Common::Mutex                      queue_mutex;
	// Shared queue submissions and presents advance this serial under queue_mutex.
	uint64_t                           queue_work_serial = 0;
	bool                               queue_has_external_producer = false;
	uint32_t                           queue_family = static_cast<uint32_t>(-1);
	vk::Queue                          queue        = nullptr;
	// KYTY_READBACK_QUEUE: second queue for guest-fault readback copies of GPU writes that have
	// already completed, so they do not wait behind queued work (null when unavailable/off).
	uint32_t                           readback_family = static_cast<uint32_t>(-1);
	vk::Queue                          readback_queue  = nullptr;

	[[nodiscard]] const vk::PhysicalDeviceProperties& GetPhysicalDeviceProperties() const {
		return physical_device_properties;
	}

	[[nodiscard]] vk::FormatProperties GetFormatProperties(vk::Format format) const {
		std::scoped_lock lock(m_format_properties_mutex);
		auto [it, inserted] = m_format_properties.try_emplace(format);
		if (inserted) {
			physical_device.getFormatProperties(format, &it->second);
		}
		return it->second;
	}

	// Sampled views of format filter linearly, as guest samplers may.
	[[nodiscard]] bool SamplesFiltered(vk::Format format) const {
		constexpr vk::FormatFeatureFlags features =
		    vk::FormatFeatureFlagBits::eSampledImage |
		    vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
		return (GetFormatProperties(format).optimalTilingFeatures & features) == features;
	}

	[[nodiscard]] vk::Result GetImageFormatProperties(vk::Format format, vk::ImageType type,
	                                                  vk::ImageTiling            tiling,
	                                                  vk::ImageUsageFlags        usage,
	                                                  vk::ImageCreateFlags       flags,
	                                                  vk::ImageFormatProperties* properties) const {
		using Key = std::tuple<vk::Format, vk::ImageType, vk::ImageTiling, vk::ImageUsageFlags,
		                       vk::ImageCreateFlags>;
		std::scoped_lock lock(m_image_format_properties_mutex);
		auto [it, inserted] =
		    m_image_format_properties.try_emplace(Key {format, type, tiling, usage, flags});
		if (inserted) {
			it->second.first = physical_device.getImageFormatProperties(format, type, tiling, usage,
			                                                            flags, &it->second.second);
		}
		if (properties != nullptr) {
			*properties = it->second.second;
		}
		return it->second.first;
	}

	[[nodiscard]] bool SupportsComputeWave64() const noexcept {
		return subgroup_size == 64u || compute_subgroup_size_control_enabled;
	}

	// At least 8: the 64-bit view of a storage binding (coherent DWORDX2 pairs, 64-bit atomics) only
	// checks the shader-side byte address, so the binding base must keep 8-byte alignment. On a device
	// with a 4-byte minimum, 64-bit stores from a base at 4 mod 8 were observed landing 4 bytes low.
	[[nodiscard]] vk::DeviceSize StorageMinAlignment() const {
		return std::max<vk::DeviceSize>(physical_device_properties.limits.minStorageBufferOffsetAlignment, 8);
	}

	[[nodiscard]] bool CreateAllocator();
	// KYTY_BOUNDS_MODE=2: allocates the verify counters (needs the allocator); false on failure.
	[[nodiscard]] bool CreateStorageBoundsVerify();
	void               DestroyAllocator();
	void               LogMemoryBudget() const;
	// On the first eErrorDeviceLost of the process, logs the driver's fault record; no-op otherwise.
	void               ReportDeviceLost(vk::Result result, const char* site) const;
	[[nodiscard]] bool CanReportMemoryUsage() const noexcept { return memory_budget_ext_enabled; }
	[[nodiscard]] uint64_t GetDeviceMemoryUsage() const;
	[[nodiscard]] uint64_t GetTotalMemoryBudget() const;

	struct HeapUsage {
		uint64_t usage        = 0; // Whole process, as reported by VK_EXT_memory_budget.
		uint64_t budget       = 0;
		uint32_t allocations  = 0;
		bool     device_local = false;
	};
	[[nodiscard]] uint32_t GetHeapUsage(std::span<HeapUsage, VK_MAX_MEMORY_HEAPS> heaps) const;
	[[nodiscard]] bool     CreateImage(const vk::ImageCreateInfo& info, VulkanImage& image);
	void                   DeleteImage(VulkanImage& image);

	uint32_t screen_width  = 0;
	uint32_t screen_height = 0;

private:
	mutable std::mutex                                 m_format_properties_mutex;
	mutable std::map<vk::Format, vk::FormatProperties> m_format_properties;
	mutable std::mutex                                 m_image_format_properties_mutex;
	mutable std::map<std::tuple<vk::Format, vk::ImageType, vk::ImageTiling, vk::ImageUsageFlags,
	                            vk::ImageCreateFlags>,
	                 std::pair<vk::Result, vk::ImageFormatProperties>>
	    m_image_format_properties;
};

// The window's device, for RequireVulkanSuccess callers that have no context at hand.
inline const GraphicContext* g_window_graphics = nullptr;

struct VulkanImageState {
	vk::PipelineStageFlags2 pl_stage    = vk::PipelineStageFlagBits2::eAllCommands;
	vk::AccessFlags2        access_mask = vk::AccessFlagBits2::eNone;
	vk::ImageLayout         layout      = vk::ImageLayout::eUndefined;
};

struct VulkanImage {
	VulkanImage() = default;
	KYTY_CLASS_NO_COPY(VulkanImage);

	vk::Format                    format      = vk::Format::eUndefined;
	vk::ImageType                 image_type  = vk::ImageType::e2D;
	vk::Extent3D                  extent      = {1, 1, 1};
	uint32_t                      layers      = 1;
	uint32_t                      mip_levels  = 1;
	uint32_t                      samples     = 1;
	vk::ImageUsageFlags           usage       = {};
	vk::ImageCreateFlags          flags       = {};
	vk::Image                     image       = nullptr;
	VulkanImageState              state;
	std::vector<VulkanImageState> subresource_states;
	VmaAllocation                allocation = nullptr;
	// Created by GraphicContext::CreateImage with parameters the image backing pool can reuse.
	bool                         poolable   = false;
};



} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_ */
