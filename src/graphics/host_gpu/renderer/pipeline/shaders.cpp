#include "common/assert.h"
#include "common/common.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "gpu_blit_shaders/gpu_mesh_indirect_spv.h"
#include "gpu_blit_shaders/gpu_sample_mask_spv.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/rectListShader.h"
#include "graphics/shader/shader.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cinttypes>
#include <chrono>
#include <cstdio>
#include <limits>
#include <span>
#include <vector>

namespace Libs::Graphics {

namespace {

thread_local PipelineCacheFeedback t_last_feedback;
thread_local bool                  t_quiet_creation = false;

void NoteCreationFeedback(vk::Result result, const vk::PipelineCreationFeedback& feedback,
                          bool graphics_pipeline) {
	t_last_feedback = {};
	if (result != vk::Result::eSuccess ||
	    !(feedback.flags & vk::PipelineCreationFeedbackFlagBits::eValid)) {
		return;
	}
	t_last_feedback.valid = true;
	t_last_feedback.hit   = static_cast<bool>(
	    feedback.flags & vk::PipelineCreationFeedbackFlagBits::eApplicationPipelineCacheHit);
	if (graphics_pipeline && !t_quiet_creation) {
		PerfStats::NoteGraphicsPipelineFeedback(t_last_feedback.hit, feedback.duration);
	}
}

} // namespace

PipelineCacheFeedback LastPipelineCacheFeedback() noexcept {
	return t_last_feedback;
}

void SetPipelineCreationQuiet(bool quiet) noexcept {
	t_quiet_creation = quiet;
}

// IDK: maybe we can remove it?
constexpr uint8_t kTemporaryVertexAttribFormat113 =
    static_cast<uint8_t>(Prospero::VertexAttribFormat::k16_16SInt);
constexpr uint32_t kTemporaryPs5BufferFormat121 = 121u;

static bool NarrowInputFormat(vk::Format& format, uint32_t& size, uint32_t used_components) {
	if (used_components == 0 || used_components >= size) {
		return false;
	}

	switch (format) {
		case vk::Format::eR32G32B32A32Sfloat:
			switch (used_components) {
				case 1: format = vk::Format::eR32Sfloat; break;
				case 2: format = vk::Format::eR32G32Sfloat; break;
				case 3: format = vk::Format::eR32G32B32Sfloat; break;
				default: return false;
			}
			size = used_components;
			return true;
		case vk::Format::eR32G32B32Sfloat:
			switch (used_components) {
				case 1: format = vk::Format::eR32Sfloat; break;
				case 2: format = vk::Format::eR32G32Sfloat; break;
				default: return false;
			}
			size = used_components;
			return true;
		case vk::Format::eR16G16B16A16Sfloat:
			switch (used_components) {
				case 1: format = vk::Format::eR16Sfloat; break;
				case 2: format = vk::Format::eR16G16Sfloat; break;
				default: return false;
			}
			size = used_components;
			return true;
		case vk::Format::eR8G8B8A8Unorm:
			switch (used_components) {
				case 1: format = vk::Format::eR8Unorm; break;
				case 2: format = vk::Format::eR8G8Unorm; break;
				default: return false;
			}
			size = used_components;
			return true;
		case vk::Format::eR8G8B8A8Snorm:
			if (used_components != 2) {
				return false;
			}
			format = vk::Format::eR8G8Snorm;
			size   = 2;
			return true;
		case vk::Format::eR8G8B8A8Uint:
			switch (used_components) {
				case 1: format = vk::Format::eR8Uint; break;
				case 2: format = vk::Format::eR8G8Uint; break;
				default: return false;
			}
			size = used_components;
			return true;
		default: break;
	}

	return false;
}

static void GetInputFormat(const ShaderBufferResource& res, vk::Format& format, uint32_t& size,
                           uint32_t used_components) {
	const auto fmt        = res.Format();
	const auto raw_format = res.RawFormat();
	if (raw_format == kTemporaryVertexAttribFormat113) {
		static bool logged_113 = false;
		if (!logged_113) {
			LOGF("InputFormat: temporary: accepting invalid PS5 buffer format 113 as "
			     "vk::Format::eR32G32B32A32Sfloat\n");
			logged_113 = true;
		}
		format = vk::Format::eR32G32B32A32Sfloat;
		size   = 4;
		if (NarrowInputFormat(format, size, used_components)) {
			LOGF("InputFormat: narrowing fmt=%u to %s for used_components=%u\n", raw_format,
			     vk::to_string(format).c_str(), used_components);
		}
		return;
	}
	if (raw_format == kTemporaryPs5BufferFormat121) {
		static bool logged_121 = false;
		if (!logged_121) {
			LOGF("InputFormat: accepting PS5 buffer format 121 as vk::Format::eR16G16Sfloat\n");
			logged_121 = true;
		}
		format = vk::Format::eR16G16Sfloat;
		size   = 2;
		return;
	}

	format = VulkanFormat(fmt);
	size   = ShaderRecompiler::Format::GetFormatInfo(fmt).component_count;
	if (format == vk::Format::eUndefined || size == 0) {
		EXIT("unknown vertex format: fmt = %u\n", raw_format);
	}

	if (NarrowInputFormat(format, size, used_components)) {
		static std::atomic<uint64_t> log_count = 0;
		auto                         log_id    = log_count.fetch_add(1);
		if (log_id < 32) {
			LOGF("VertexInput: narrowed vertex format to %" PRIu32
			     " component(s) for shader fetch\n",
			     used_components);
		}
	}
}

std::vector<vk::Format> VertexInputFormats(const ShaderVertexInputInfo&                    input_info,
                                           const ShaderRecompiler::IR::CompiledShaderInfo& program) {
	EXIT_IF(input_info.resources_num < 0 || input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
	std::vector<vk::Format> formats(static_cast<size_t>(input_info.resources_num));
	for (int index = 0; index < input_info.resources_num; index++) {
		const auto& resource      = input_info.resources[index];
		const auto  registers_num = input_info.resources_dst[index].registers_num;
		EXIT_IF(registers_num < 1 || registers_num > 4);
		const auto compiled_components = program.info.vertex_fetch_components[index];
		const auto used_components =
		    compiled_components > 0 ? static_cast<int>(compiled_components) : registers_num;
		uint32_t attr_size = 4;
		GetInputFormat(resource, formats[index], attr_size, static_cast<uint32_t>(used_components));
		if (graphics_debug_dump_enabled()) {
			LOGF("VertexInputFormat[%d]: fmt=%d src_fmt=%u dst=v%u regs=%u fetched_components=%u "
			     "attr_size=%u swizzle=%u,%u,%u,%u\n",
			     index, static_cast<int>(formats[index]), static_cast<uint32_t>(resource.Format()),
			     static_cast<uint32_t>(input_info.resources_dst[index].register_start),
			     static_cast<uint32_t>(registers_num), static_cast<uint32_t>(used_components),
			     attr_size, static_cast<uint32_t>(resource.DstSelX()),
			     static_cast<uint32_t>(resource.DstSelY()), static_cast<uint32_t>(resource.DstSelZ()),
			     static_cast<uint32_t>(resource.DstSelW()));
		}
		if (resource.OutOfBounds() != 0) {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				LOGF("VertexInput: temporary: accepting PS5 out-of-bounds behavior %" PRIu8 "\n",
				     resource.OutOfBounds());
			}
		}
	}
	return formats;
}

static vk::BlendFactor GetBlendFactor(uint32_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kZero: return vk::BlendFactor::eZero;
		case Prospero::BlendFactor::kOne: return vk::BlendFactor::eOne;
		case Prospero::BlendFactor::kSrcColor: return vk::BlendFactor::eSrcColor;
		case Prospero::BlendFactor::kOneMinusSrcColor: return vk::BlendFactor::eOneMinusSrcColor;
		case Prospero::BlendFactor::kSrcAlpha: return vk::BlendFactor::eSrcAlpha;
		case Prospero::BlendFactor::kOneMinusSrcAlpha: return vk::BlendFactor::eOneMinusSrcAlpha;
		case Prospero::BlendFactor::kDstAlpha: return vk::BlendFactor::eDstAlpha;
		case Prospero::BlendFactor::kOneMinusDstAlpha: return vk::BlendFactor::eOneMinusDstAlpha;
		case Prospero::BlendFactor::kDstColor: return vk::BlendFactor::eDstColor;
		case Prospero::BlendFactor::kOneMinusDstColor: return vk::BlendFactor::eOneMinusDstColor;
		case Prospero::BlendFactor::kSrcAlphaSaturate: return vk::BlendFactor::eSrcAlphaSaturate;
		case Prospero::BlendFactor::kConstantColor: return vk::BlendFactor::eConstantColor;
		case Prospero::BlendFactor::kOneMinusConstantColor:
			return vk::BlendFactor::eOneMinusConstantColor;
		case Prospero::BlendFactor::kSrc1Color: return vk::BlendFactor::eSrc1Color;
		case Prospero::BlendFactor::kOneMinusSrc1Color: return vk::BlendFactor::eOneMinusSrc1Color;
		case Prospero::BlendFactor::kSrc1Alpha: return vk::BlendFactor::eSrc1Alpha;
		case Prospero::BlendFactor::kOneMinusSrc1Alpha: return vk::BlendFactor::eOneMinusSrc1Alpha;
		case Prospero::BlendFactor::kConstantAlpha: return vk::BlendFactor::eConstantAlpha;
		case Prospero::BlendFactor::kOneMinusConstantAlpha:
			return vk::BlendFactor::eOneMinusConstantAlpha;
		default: EXIT("unknown factor: %u\n", factor);
	}
	return vk::BlendFactor::eZero;
}

static vk::BlendOp GetBlendOp(uint32_t op) {
	switch (static_cast<Prospero::BlendOp>(op)) {
		case Prospero::BlendOp::kAdd: return vk::BlendOp::eAdd;
		case Prospero::BlendOp::kSubtract: return vk::BlendOp::eSubtract;
		case Prospero::BlendOp::kMin: return vk::BlendOp::eMin;
		case Prospero::BlendOp::kMax: return vk::BlendOp::eMax;
		case Prospero::BlendOp::kReverseSubtract: return vk::BlendOp::eReverseSubtract;
		default: EXIT("unknown op: %u\n", op);
	}
	return vk::BlendOp::eAdd;
}

void AddLayoutBindings(std::vector<vk::DescriptorSetLayoutBinding>& descriptor_bindings,
                       const ShaderRecompiler::IR::CompiledShaderInfo& program,
                       vk::ShaderStageFlagBits                         stage) {
	for (auto mask = program.bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
		const auto index = std::countr_zero(mask);
		const auto kind = static_cast<ShaderRecompiler::IR::DescriptorBindingKind>(index);
		descriptor_bindings.push_back(
		    {ShaderRecompiler::IR::NativeBinding(program.stage, kind), NativeDescriptorType(kind),
		     program.bindings.descriptor_counts[index], stage, nullptr});
	}
}

// AMD's Windows driver fails (VK_ERROR_UNKNOWN) to create a ray-query pipeline whose layout has a
// descriptor set but no acceleration-structure binding. Ray queries reach the TLAS by address and
// never read this binding: it only makes the layout acceptable to that driver.
static void AddRayQueryLayoutBinding(std::vector<vk::DescriptorSetLayoutBinding>& descriptor_bindings,
                                     vk::ShaderStageFlags                         stages) {
	uint32_t binding = 0;
	for (const auto& existing: descriptor_bindings) {
		binding = std::max(binding, existing.binding + 1);
	}
	descriptor_bindings.push_back(
	    {binding, vk::DescriptorType::eAccelerationStructureKHR, 1, stages, nullptr});
}

std::optional<DescriptorStageExcess> FindDescriptorStageExcess(
    std::span<const vk::DescriptorSetLayoutBinding> bindings, const vk::PhysicalDeviceLimits& limits) {
	std::array<uint64_t, 32> stage_buffers {}, stage_resources {}, stage_samplers {};
	for (const auto& binding: bindings) {
		const bool storage = binding.descriptorType == vk::DescriptorType::eStorageBuffer;
		const bool sampler = binding.descriptorType == vk::DescriptorType::eSampler;
		for (auto stages = static_cast<uint32_t>(binding.stageFlags); stages != 0; stages &= stages - 1u) {
			const auto stage = std::countr_zero(stages);
			if (storage) stage_buffers[stage] += binding.descriptorCount;
			if (sampler) stage_samplers[stage] += binding.descriptorCount;
			else
				stage_resources[stage] += binding.descriptorCount;
			if (stage_buffers[stage] > limits.maxPerStageDescriptorStorageBuffers ||
			    stage_resources[stage] > limits.maxPerStageResources ||
			    stage_samplers[stage] > limits.maxPerStageDescriptorSamplers) {
				return DescriptorStageExcess {static_cast<uint32_t>(stage), stage_buffers[stage],
				                              stage_resources[stage], stage_samplers[stage]};
			}
		}
	}
	return std::nullopt;
}

// Creates the descriptor set layout and the pipeline layout that uses it.
static void CreateLayouts(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                          std::span<const vk::DescriptorSetLayoutBinding> bindings) {
	const auto& limits = graphics.GetPhysicalDeviceProperties().limits;
	if (const auto excess = FindDescriptorStageExcess(bindings, limits)) {
		EXIT("native descriptor stage %u exceeds device limits: buffers=%" PRIu64
		     "/%u resources=%" PRIu64 "/%u samplers=%" PRIu64 "/%u\n", excess->stage, excess->buffers,
		     limits.maxPerStageDescriptorStorageBuffers, excess->resources, limits.maxPerStageResources,
		     excess->samplers, limits.maxPerStageDescriptorSamplers);
	}
	uint64_t descriptor_count = 0;
	uint64_t storage_buffers = 0;
	uint64_t samplers = 0;
	for (const auto& binding: bindings) {
		descriptor_count += binding.descriptorCount;
		if (binding.descriptorType == vk::DescriptorType::eStorageBuffer) storage_buffers += binding.descriptorCount;
		if (binding.descriptorType == vk::DescriptorType::eSampler) samplers += binding.descriptorCount;
	}
	if (samplers > limits.maxDescriptorSetSamplers) {
		EXIT("native sampler descriptors exceed device limit: %" PRIu64 "/%u\n", samplers, limits.maxDescriptorSetSamplers);
	}
	if (storage_buffers > limits.maxDescriptorSetStorageBuffers) {
		EXIT("native storage-buffer descriptors exceed device limit: %" PRIu64 "/%u\n",
		     storage_buffers, limits.maxDescriptorSetStorageBuffers);
	}
	pipeline.uses_push_descriptors =
	    UsePushDescriptors(descriptor_count, graphics.max_push_descriptors);

	vk::DescriptorSetLayoutCreateInfo create {};
	create.flags        = pipeline.uses_push_descriptors
	                          ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
	                          : vk::DescriptorSetLayoutCreateFlags {};
	create.bindingCount = static_cast<uint32_t>(bindings.size());
	create.pBindings    = bindings.data();
	EXIT_IF(graphics.device.createDescriptorSetLayout(
	            &create, nullptr, &pipeline.descriptor_set_layout) != vk::Result::eSuccess);
	const vk::PushConstantRange push_constants {pipeline.push_stages, 0,
	                                            ShaderRecompiler::IR::NativePushConstantSize};
	const std::array set_layouts {pipeline.descriptor_set_layout, graphics.image_heap_layout};

	vk::PipelineLayoutCreateInfo pipeline_layout_info {};
	pipeline_layout_info.setLayoutCount         = pipeline.uses_image_heap ? 2u : 1u;
	pipeline_layout_info.pSetLayouts            = set_layouts.data();
	pipeline_layout_info.pushConstantRangeCount = 1;
	pipeline_layout_info.pPushConstantRanges    = &push_constants;

	EXIT_NOT_IMPLEMENTED(graphics.device.createPipelineLayout(&pipeline_layout_info, nullptr,
	                                                          &pipeline.pipeline_layout) !=
	                     vk::Result::eSuccess);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const PipelineRenderingState&        rendering,
                            const PipelineVertexInputState&      vertex_input,
                            const PipelineStaticParameters&      static_params,
                            std::span<const ShaderModule* const> vertex_stages,
                            const ShaderModule* pixel, vk::PipelineCache driver_cache, bool cached_only) {
	EXIT_IF(cached_only && !graphics.pipeline_cache_control_enabled);
	EXIT_IF(vertex_stages.size() != 1 && vertex_stages.size() != 3);
	const auto& vertex         = *vertex_stages.front();
	const auto& vertex_program = vertex.handle;
	const auto* pixel_program  = pixel != nullptr ? &pixel->handle : nullptr;
	const bool  tessellation   = vertex_stages.size() == 3;
	const bool ps_active = pixel != nullptr;
	const bool with_depth = rendering.depth_format != vk::Format::eUndefined ||
	                        rendering.stencil_format != vk::Format::eUndefined;
	const bool mesh = vertex.program.stage == ShaderType::Mesh;
	EXIT_NOT_IMPLEMENTED(mesh && !graphics.mesh_shader_enabled);
	const bool rect_list =
	    !mesh && !tessellation && static_params.topology == vk::PrimitiveTopology::ePatchList;

	vk::ShaderModule tess_control_shader_module = nullptr;
	vk::ShaderModule tess_eval_shader_module    = nullptr;
	// Indirect mesh draws: the task shader reads the records (gpu_mesh_indirect.task).
	EXIT_NOT_IMPLEMENTED(vertex.mesh_task && !graphics.task_shader_enabled);
	const auto task_module =
	    vertex.mesh_task ? CompileSPV(GPU_MESH_INDIRECT_SPV, graphics.device) : vk::ShaderModule {};

	if (rect_list) {
		const auto shaders = BuildRectListShaders(
		    pixel != nullptr ? std::span<const RectListParameter>(pixel->rect_parameters)
		                     : std::span<const RectListParameter> {},
		    vertex.program.param_export_mask);
		tess_control_shader_module = CompileSPV(shaders.control, graphics.device);
		tess_eval_shader_module    = CompileSPV(shaders.evaluation, graphics.device);
	}

	const uint32_t                   layer_limit = static_params.layer_limit;
	const vk::SpecializationMapEntry layer_entry {ShaderRecompiler::IR::LayerLimitSpecId, 0, sizeof(layer_limit)};
	const vk::SpecializationInfo     layer_info {1, &layer_entry, sizeof(layer_limit), &layer_limit};

	const uint32_t excluded_samples[2] {static_params.excluded_samples[0], static_params.excluded_samples[1]};
	const bool     excludes_samples = (excluded_samples[0] | excluded_samples[1]) != 0;
	const auto sample_mask_module =
	    excludes_samples && !ps_active ? CompileSPV(GPU_SAMPLE_MASK_SPV, graphics.device) : vk::ShaderModule {};
	constexpr vk::SpecializationMapEntry excluded_entries[2] {
	    {ShaderRecompiler::IR::ExcludedSamplesSpecId[0], 0, sizeof(uint32_t)},
	    {ShaderRecompiler::IR::ExcludedSamplesSpecId[1], sizeof(uint32_t), sizeof(uint32_t)}};
	const vk::SpecializationInfo excluded_info {2, excluded_entries, sizeof(excluded_samples), excluded_samples};

	vk::PipelineShaderStageCreateInfo shader_stages[4] {};
	uint32_t                          shader_stage_count = 0;
	for (const auto* stage: vertex_stages) {
		shader_stages[shader_stage_count++] = {.stage  = NativeShaderStage(stage->program.stage),
		                                       .module = stage->handle.module,
		                                       .pName  = "main",
		                                       .pSpecializationInfo = layer_limit != 0 ? &layer_info : nullptr};
	}
	if (task_module) {
		shader_stages[shader_stage_count++] = {.stage  = vk::ShaderStageFlagBits::eTaskEXT,
		                                       .module = task_module,
		                                       .pName  = "main"};
	}
	if (rect_list) {
		shader_stages[shader_stage_count++] = {.stage =
		                                           vk::ShaderStageFlagBits::eTessellationControl,
		                                       .module = tess_control_shader_module,
		                                       .pName  = "main"};
		shader_stages[shader_stage_count++] = {.stage =
		                                           vk::ShaderStageFlagBits::eTessellationEvaluation,
		                                       .module = tess_eval_shader_module,
		                                       .pName  = "main"};
	}
	if (ps_active || excludes_samples) {
		shader_stages[shader_stage_count++] = {.stage  = vk::ShaderStageFlagBits::eFragment,
		                                       .module = ps_active ? pixel->handle.module : sample_mask_module,
		                                       .pName  = "main",
		                                       .pSpecializationInfo = excludes_samples ? &excluded_info : nullptr};
	}

	vk::VertexInputAttributeDescription input_attr[ShaderVertexInputInfo::RES_MAX] {};
	vk::VertexInputBindingDescription   input_desc[ShaderVertexInputInfo::RES_MAX] {};

	for (uint32_t binding = 0; binding < vertex_input.binding_count; binding++) {
		input_desc[binding].binding   = binding;
		input_desc[binding].stride    = vertex_input.bindings[binding].stride;
		input_desc[binding].inputRate = vertex_input.bindings[binding].instance
		                                    ? vk::VertexInputRate::eInstance
		                                    : vk::VertexInputRate::eVertex;
	}
	EXIT_IF(!mesh && vertex.vertex_formats.size() != vertex_input.attribute_count);
	for (uint32_t index = 0; index < vertex_input.attribute_count; index++) {
		input_attr[index].binding  = vertex_input.attributes[index].binding;
		input_attr[index].location = index;
		input_attr[index].offset   = vertex_input.attributes[index].offset;
		input_attr[index].format   = vertex.vertex_formats[index];
	}

	vk::PipelineVertexInputStateCreateInfo vertex_input_info {};
	vertex_input_info.vertexBindingDescriptionCount   = vertex_input.binding_count;
	vertex_input_info.pVertexBindingDescriptions      = input_desc;
	vertex_input_info.vertexAttributeDescriptionCount = vertex_input.attribute_count;
	vertex_input_info.pVertexAttributeDescriptions    = input_attr;

	vk::PipelineInputAssemblyStateCreateInfo input_assembly {};
	input_assembly.topology = static_params.topology;
	input_assembly.primitiveRestartEnable =
	    static_params.primitive_restart_enable ? VK_TRUE : VK_FALSE;

	vk::PipelineViewportDepthClipControlCreateInfoEXT depth_clip_control {};
	depth_clip_control.negativeOneToOne = (static_params.negative_one_to_one ? VK_TRUE : VK_FALSE);

	vk::PipelineViewportStateCreateInfo viewport_state {};
	viewport_state.pNext = &depth_clip_control;

	vk::PipelineRasterizationDepthClipStateCreateInfoEXT clip_ext {};
	clip_ext.depthClipEnable = static_params.depth_clip_enable ? VK_TRUE : VK_FALSE;

	vk::PipelineRasterizationStateCreateInfo rasterizer {};
	// MoltenVK lacks VK_EXT_depth_clip_enable; omit the depth-clip struct on macOS and accept
	// Vulkan's default depth clipping (enabled) instead of the PS5's clamp behavior.
#if !defined(__APPLE__)
	// The DB clamps depth to the viewport range after polygon offset is applied.
	rasterizer.depthClampEnable = VK_TRUE;
	rasterizer.pNext = &clip_ext;
#endif
	vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_vertex {};
	// Without the feature a last-vertex key (another GPU's store) draws with the first vertex.
	if (graphics.provoking_vertex_last_enabled) {
		provoking_vertex.provokingVertexMode = static_params.provoking_vtx_last
		    ? vk::ProvokingVertexModeEXT::eLastVertex : vk::ProvokingVertexModeEXT::eFirstVertex;
		provoking_vertex.pNext = rasterizer.pNext;
		rasterizer.pNext = &provoking_vertex;
	}
	rasterizer.polygonMode = static_params.polygon_mode;

	vk::PipelineMultisampleStateCreateInfo multisampling {};
	multisampling.sampleShadingEnable  = static_params.sample_shading_enable ? VK_TRUE : VK_FALSE;
	multisampling.rasterizationSamples = vulkan_sample_count(static_params.samples);
	multisampling.minSampleShading     = 1.0f;
	multisampling.alphaToCoverageEnable =
	    static_params.alpha_to_coverage_enable ? VK_TRUE : VK_FALSE;

	vk::PipelineColorBlendAttachmentState color_blend_attachment[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	for (uint32_t i = 0; i < rendering.color_count; i++) {
		EXIT_NOT_IMPLEMENTED((static_params.color_mask[i] & ~0x0fu) != 0);
		color_blend_attachment[i].colorWriteMask =
		    vk::ColorComponentFlags {sample_mask_module ? 0u : static_params.color_mask[i]};
		color_blend_attachment[i].blendEnable = static_params.blend_enable[i] ? VK_TRUE : VK_FALSE;
		color_blend_attachment[i].srcColorBlendFactor =
		    GetBlendFactor(static_params.color_srcblend[i]);
		color_blend_attachment[i].dstColorBlendFactor =
		    GetBlendFactor(static_params.color_destblend[i]);
		color_blend_attachment[i].colorBlendOp = GetBlendOp(static_params.color_comb_fcn[i]);
		color_blend_attachment[i].srcAlphaBlendFactor =
		    (static_params.separate_alpha_blend[i]
		         ? GetBlendFactor(static_params.alpha_srcblend[i])
		         : color_blend_attachment[i].srcColorBlendFactor);
		color_blend_attachment[i].dstAlphaBlendFactor =
		    (static_params.separate_alpha_blend[i]
		         ? GetBlendFactor(static_params.alpha_destblend[i])
		         : color_blend_attachment[i].dstColorBlendFactor);
		color_blend_attachment[i].alphaBlendOp =
		    (static_params.separate_alpha_blend[i] ? GetBlendOp(static_params.alpha_comb_fcn[i])
		                                           : color_blend_attachment[i].colorBlendOp);
	}

	vk::PipelineColorBlendStateCreateInfo color_blending {};
	color_blending.attachmentCount = rendering.color_count;
	color_blending.pAttachments    = color_blend_attachment;

	std::vector<vk::DescriptorSetLayoutBinding> descriptor_bindings;
	pipeline.push_stages = vk::ShaderStageFlagBits::eFragment;
	if (task_module) {
		pipeline.push_stages |= vk::ShaderStageFlagBits::eTaskEXT;
	}
	bool ray_query = false;
	for (const auto* stage: vertex_stages) {
		const auto native_stage = NativeShaderStage(stage->program.stage);
		AddLayoutBindings(descriptor_bindings, stage->program, native_stage);
		pipeline.uses_image_heap |= stage->program.info.uses_image_heap;
		pipeline.push_stages |= native_stage;
		ray_query |= stage->program.info.ray_query;
	}
	if (ps_active) {
		AddLayoutBindings(descriptor_bindings, pixel->program, vk::ShaderStageFlagBits::eFragment);
		pipeline.uses_image_heap |= pixel->program.info.uses_image_heap;
		ray_query |= pixel->program.info.ray_query;
	}
	if (ray_query) {
		AddRayQueryLayoutBinding(descriptor_bindings, pipeline.push_stages);
	}
	CreateLayouts(graphics, pipeline, descriptor_bindings);

	EXIT_NOT_IMPLEMENTED(pipeline.pipeline_layout == nullptr);

	vk::PipelineDepthStencilStateCreateInfo depth_stencil_info {};

	std::vector<vk::DynamicState> dynamic_states {
	    vk::DynamicState::eViewportWithCount,
	    vk::DynamicState::eScissorWithCount,
	    vk::DynamicState::eLineWidth,
	    vk::DynamicState::eCullMode,
	    vk::DynamicState::eFrontFace,
	    vk::DynamicState::eDepthTestEnable,
	    vk::DynamicState::eDepthWriteEnable,
	    vk::DynamicState::eDepthCompareOp,
	    vk::DynamicState::eDepthBiasEnable,
	    vk::DynamicState::eDepthBias,
	    vk::DynamicState::eStencilTestEnable,
	    vk::DynamicState::eStencilOp,
	    vk::DynamicState::eStencilCompareMask,
	    vk::DynamicState::eStencilReference,
	    vk::DynamicState::eStencilWriteMask,
	    vk::DynamicState::eBlendConstants,
	};
#if !defined(__APPLE__)
	dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
	dynamic_states.push_back(vk::DynamicState::eDepthBounds);
#endif
	if (graphics.attachment_feedback_loop_dynamic) {
		dynamic_states.push_back(vk::DynamicState::eAttachmentFeedbackLoopEnableEXT);
	}

	vk::PipelineDynamicStateCreateInfo dynamic_state {};
	dynamic_state.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
	dynamic_state.pDynamicStates    = dynamic_states.data();

	vk::GraphicsPipelineCreateInfo  pipeline_info {};
	vk::PipelineRenderingCreateInfo rendering_info {};
	rendering_info.colorAttachmentCount    = rendering.color_count;
	rendering_info.pColorAttachmentFormats = rendering.color_formats.data();
	rendering_info.depthAttachmentFormat   = rendering.depth_format;
	rendering_info.stencilAttachmentFormat = rendering.stencil_format;
	pipeline_info.pNext                    = &rendering_info;
	// Driver cache hit or miss of this creation (core in Vulkan 1.3; drivers may leave it invalid).
	vk::PipelineCreationFeedback           creation_feedback {};
	vk::PipelineCreationFeedbackCreateInfo feedback_info {};
	feedback_info.pPipelineCreationFeedback = &creation_feedback;
	feedback_info.pNext                     = rendering_info.pNext;
	rendering_info.pNext                    = &feedback_info;
	pipeline_info.stageCount               = shader_stage_count;
	pipeline_info.pStages                  = shader_stages;
	pipeline_info.pVertexInputState        = mesh ? nullptr : &vertex_input_info;
	pipeline_info.pInputAssemblyState      = mesh ? nullptr : &input_assembly;
	vk::PipelineTessellationStateCreateInfo tessellation_state {};
	tessellation_state.patchControlPoints = static_params.patch_control_points;
	EXIT_IF((rect_list || tessellation) != (static_params.patch_control_points != 0));
	pipeline_info.pTessellationState = (rect_list || tessellation) ? &tessellation_state : nullptr;
	pipeline_info.pViewportState          = &viewport_state;
	pipeline_info.pRasterizationState     = &rasterizer;
	pipeline_info.pMultisampleState       = &multisampling;
	pipeline_info.pDepthStencilState      = (with_depth ? &depth_stencil_info : nullptr);
	pipeline_info.pColorBlendState        = &color_blending;
	pipeline_info.pDynamicState           = &dynamic_state;
	pipeline_info.layout                  = pipeline.pipeline_layout;
	if (rendering.depth_feedback && !graphics.attachment_feedback_loop_dynamic) {
		pipeline_info.flags |= vk::PipelineCreateFlagBits::eDepthStencilAttachmentFeedbackLoopEXT;
	}

	if (cached_only) {
		pipeline_info.flags |= vk::PipelineCreateFlagBits::eFailOnPipelineCompileRequired;
	}

	// Bound the launch witness to the first CP pipeline calls in the biased guest.
	static thread_local unsigned guest_pipeline_calls = 0;
	const bool trace_creation = Common::GuestMemory::base && GuestGpu::IsGpuThread() && guest_pipeline_calls < 8;
	const auto start = trace_creation ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	if (trace_creation) {
		++guest_pipeline_calls;
		std::fprintf(stderr, "GUEST_GRAPHICS_PIPELINE_CREATE phase=begin ordinal=%u vs=%" PRIu64 " ps=%" PRIu64 "\n",
		             guest_pipeline_calls, vertex_program.id, ps_active ? pixel_program->id : 0);
	}
	const auto result = graphics.device.createGraphicsPipelines(driver_cache, 1, &pipeline_info,
	                                                            nullptr, &pipeline.pipeline);
	if (trace_creation) {
		const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
		std::fprintf(stderr, "GUEST_GRAPHICS_PIPELINE_CREATE phase=end ordinal=%u result=%d elapsed_ms=%lld\n",
		             guest_pipeline_calls, int(result), static_cast<long long>(ms.count()));
	}
	const bool uncached = cached_only && result == vk::Result::ePipelineCompileRequired;
	NoteCreationFeedback(result, creation_feedback, true);
	if (tessellation && !t_quiet_creation && !uncached) {
		PerfStats::NoteTessPipeline(t_last_feedback.valid && !t_last_feedback.hit, creation_feedback.duration);
	}
	if (uncached) {
		graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
		graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
		pipeline = {};
	} else if (result != vk::Result::eSuccess) {
		EXIT("graphics pipeline creation failed: result=%s (%d) stages=0x%016" PRIx64 ",0x%016" PRIx64
		     ",0x%016" PRIx64 " ps=0x%016" PRIx64 "\n",
		     vk::to_string(result).c_str(), static_cast<int32_t>(result), vertex_stages[0]->program.shader_hash,
		     vertex_stages.size() == 3 ? vertex_stages[1]->program.shader_hash : uint64_t {0},
		     vertex_stages.size() == 3 ? vertex_stages[2]->program.shader_hash : uint64_t {0},
		     pixel != nullptr ? pixel->program.shader_hash : uint64_t {0});
	}

	EXIT_NOT_IMPLEMENTED(!uncached && pipeline.pipeline == nullptr);

	if (tess_control_shader_module != nullptr) {
		graphics.device.destroyShaderModule(tess_control_shader_module, nullptr);
	}
	if (tess_eval_shader_module != nullptr) {
		graphics.device.destroyShaderModule(tess_eval_shader_module, nullptr);
	}
	if (task_module) {
		graphics.device.destroyShaderModule(task_module, nullptr);
	}
	if (sample_mask_module) {
		graphics.device.destroyShaderModule(sample_mask_module, nullptr);
	}
	return !uncached;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderModule& compute, vk::PipelineCache driver_cache,
                            bool dispatch_base) {
	const auto compute_module = compute.handle.module;
	EXIT_IF(compute_module == nullptr);

	vk::PipelineShaderStageCreateInfo                     comp_shader_stage_info {};
	vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo comp_subgroup_size {};
	comp_shader_stage_info.stage  = vk::ShaderStageFlagBits::eCompute;
	comp_shader_stage_info.module = compute_module;
	comp_shader_stage_info.pName  = "main";
	// A two-lane module (subgroup_size 32) run on 64-lane subgroups would read the wrong lanes.
	const auto subgroup_size = compute.program.subgroup_size;
	if (graphics.compute_subgroup_size_control_enabled &&
	    subgroup_size >= graphics.min_subgroup_size && subgroup_size <= graphics.max_subgroup_size) {
		comp_subgroup_size.requiredSubgroupSize = subgroup_size;
		comp_shader_stage_info.pNext            = &comp_subgroup_size;
	}

	std::vector<vk::DescriptorSetLayoutBinding> descriptor_bindings;
	AddLayoutBindings(descriptor_bindings, compute.program, vk::ShaderStageFlagBits::eCompute);
	if (compute.program.info.ray_query) {
		AddRayQueryLayoutBinding(descriptor_bindings, vk::ShaderStageFlagBits::eCompute);
	}
	pipeline.uses_image_heap = compute.program.info.uses_image_heap;
	pipeline.push_stages     = vk::ShaderStageFlagBits::eCompute;
	CreateLayouts(graphics, pipeline, descriptor_bindings);

	EXIT_NOT_IMPLEMENTED(pipeline.pipeline_layout == nullptr);

	vk::ComputePipelineCreateInfo info {};
	if (compute.program.info.uses_gds || dispatch_base) {
		info.flags = vk::PipelineCreateFlagBits::eDispatchBase;
	}
	info.stage             = comp_shader_stage_info;
	info.layout            = pipeline.pipeline_layout;
	vk::PipelineCreationFeedback           creation_feedback {};
	vk::PipelineCreationFeedbackCreateInfo feedback_info {};
	feedback_info.pPipelineCreationFeedback = &creation_feedback;
	feedback_info.pNext                     = info.pNext;
	info.pNext                              = &feedback_info;

	const auto result =
	    graphics.device.createComputePipelines(driver_cache, 1, &info, nullptr, &pipeline.pipeline);
	NoteCreationFeedback(result, creation_feedback, false);
	if (result != vk::Result::eSuccess) {
		EXIT("compute pipeline creation failed: result=%s (%d) module=0x%016" PRIx64 " shader=0x%016" PRIx64
		     " wave=%u gds=%u image_heap=%u push_descriptors=%u\n",
		     vk::to_string(result).c_str(), static_cast<int32_t>(result), compute.handle.id,
		     compute.program.shader_hash, compute.program.wave_size, compute.program.info.uses_gds ? 1u : 0u,
		     compute.program.info.uses_image_heap ? 1u : 0u, pipeline.uses_push_descriptors ? 1u : 0u);
	}

	EXIT_NOT_IMPLEMENTED(pipeline.pipeline == nullptr);
}

} // namespace Libs::Graphics
