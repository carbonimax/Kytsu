#include "graphics/host_gpu/renderer/renderDraw.h"

#include "common/assert.h"
#include "common/guestMemory.h"
#include "graphics/shader/shaderCompiler.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/gpuMarkers.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/cpEngagePolicy.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/cache/refreshProf.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/meshIndirectPolicy.h"
#include "graphics/host_gpu/renderer/meshSlices.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <xxhash.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics {

std::pair<int32_t, uint32_t> ResolveDrawOffsets(uint32_t                     index_offset,
                                                const ShaderVertexInputInfo& vs_input_info,
                                                int32_t first_vertex, uint32_t first_instance) {
	// A table that stayed native reads memory itself and adds the patched SGPRs: passing the
	// bases as well would apply them twice.
	if (!vs_input_info.fetch_embedded) {
		return {static_cast<int32_t>(index_offset), 0};
	}

	EXIT_IF(!vs_input_info.stage);
	const auto& program   = *vs_input_info.stage.program;
	const auto& resources = *vs_input_info.stage.resources;
	// The translator takes a recognized prolog SGPR off the index VGPRs, so the host index must
	// carry it, also when the fetch yields only constants. Rewritten fetches read host attributes,
	// whose index includes the Vulkan bases.
	const auto rewritten    = std::ranges::any_of(program.info.vertex_fetch_components,
	                                              [](uint8_t components) { return components != 0; });
	const auto fetch_offset = [&](int32_t sgpr, uint32_t first) {
		const auto index = static_cast<uint32_t>(sgpr) - program.user_data_base;
		return index < resources.user_data.size() ? resources.user_data[index]
		       : rewritten                        ? first
		                                          : 0u;
	};
	return {static_cast<int32_t>(index_offset + fetch_offset(program.info.vertex_offset_sgpr,
	                                                         static_cast<uint32_t>(first_vertex))),
	        fetch_offset(program.info.instance_offset_sgpr, first_instance)};
}

static std::atomic<uint32_t> g_draw_state_log_count   = 0;
static std::atomic<uint32_t> g_draw_input_log_count   = 0;
static std::atomic<uint32_t> g_mrt_state_log_count    = 0;

static std::atomic<uint32_t> g_framebuffer_skip_log_count = 0;

static float ConvertPolygonOffsetConstantFactor(float guest_factor, const HW::PolyOffset& offset,
                                                vk::Format host_depth_format) {
	if (offset.db_is_float_fmt) {
		return guest_factor;
	}

	int host_depth_bits = 0;
	switch (host_depth_format) {
		case vk::Format::eD16Unorm:
		case vk::Format::eD16UnormS8Uint: host_depth_bits = 16; break;
		case vk::Format::eD24UnormS8Uint: host_depth_bits = 24; break;
		default:
			// A fixed-point guest bias cannot be represented exactly by a floating-point host
			// attachment without VK_EXT_depth_bias_control.
			return guest_factor;
	}
	return std::ldexp(guest_factor, host_depth_bits + offset.neg_num_db_bits);
}

static const char* RenderColorTypeName(const RenderColorInfo& color) {
	return color.image_id ? "RenderTexture" : "NoColorOutput";
}

static void LogFramebufferSkip(const char* draw_name, const RenderColorInfo& color,
                               const RenderDepthInfo& depth, const CommandBuffer& buffer,
                               uint32_t index_count, uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	auto log_id = g_framebuffer_skip_log_count.fetch_add(1, std::memory_order_relaxed);
	if (log_id >= 128) {
		return;
	}

	LOGF(
	    "DrawFramebufferSkip[%u]: %s color=%s color_addr=0x%010" PRIx64 " color_size=0x%016" PRIx64
	    " color_image=%s depth_format=%s depth_image=%s depth_vaddr_num=%d target_mask=0x%08" PRIx32
	    " prim=%u index_count=%u flags=0x%08" PRIx32 "\n",
	    log_id, draw_name, RenderColorTypeName(color), color.desc.info.data.address,
	    color.desc.info.data.size, color.image_id ? "yes" : "no",
	    vk::to_string(depth.desc.view_info.format).c_str(), depth.image_id ? "yes" : "no",
	    static_cast<int>(!depth.desc.info.data.Empty()) +
	        static_cast<int>(depth.desc.info.HasStencil()),
	    ctx.GetRenderTargetMask(), static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags);
}

static void LogMrtState(const char* draw_name, const CommandBuffer& buffer,
                        const ShaderPixelInputInfo& ps_input_info) {
	const auto& ctx            = buffer.GetRegisters();
	const auto& sh_regs        = ctx.GetShaderRegisters();
	const auto  rt_mask        = ctx.GetRenderTargetMask();
	const auto  cb_shader_mask = sh_regs.m_cbShaderMask;
	const auto& bc0            = ctx.GetBlendControl(0);

	auto log_id = g_mrt_state_log_count.fetch_add(1);
	if (log_id >= 32) {
		return;
	}

	LOGF("MrtState[%u]: %s rt_mask=0x%08" PRIx32 " cb_shader_mask=0x%08" PRIx32
	     " blend0=%s src=%u dst=%u alpha_src=%u alpha_dst=%u sep_alpha=%s\n",
	     log_id, draw_name, rt_mask, cb_shader_mask, bc0.enable ? "true" : "false",
	     bc0.color_srcblend, bc0.color_destblend, bc0.alpha_srcblend, bc0.alpha_destblend,
	     bc0.separate_alpha_blend ? "true" : "false");

	for (uint32_t i = 0; i < 8; i++) {
		const auto& rt  = ctx.GetRenderTarget(i);
		const auto& bc  = ctx.GetBlendControl(i);
		const auto  ctm = (rt_mask >> (i * 4u)) & 0x0fu;
		const auto  csm = (cb_shader_mask >> (i * 4u)) & 0x0fu;

		if (rt.base.addr == 0 && ps_input_info.target_output_mode[i] == 0 && ctm == 0 && csm == 0 &&
		    !bc.enable) {
			continue;
		}

		LOGF("MrtState[%u]: slot=%u addr=0x%010" PRIx64
		     " target_mask=0x%x shader_mask=0x%x out_mode=%u"
		     " fmt=0x%08" PRIx32 " nfmt=0x%08" PRIx32 " order=0x%08" PRIx32
		     " width=%u height=%u tile=%u"
		     " blend=%s src=%u dst=%u alpha_src=%u alpha_dst=%u\n",
		     log_id, i, rt.base.addr, ctm, csm, ps_input_info.target_output_mode[i],
		     static_cast<uint32_t>(rt.info.format), static_cast<uint32_t>(rt.info.channel_type),
		     static_cast<uint32_t>(rt.info.channel_order), rt.attrib2.width + 1,
		     rt.attrib2.height + 1, static_cast<uint32_t>(rt.attrib3.tile_mode),
		     bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.alpha_srcblend,
		     bc.alpha_destblend);
	}
}

static void LogDrawTargetState(const char* draw_name, const RenderColorInfo& color,
                               const RenderDepthInfo& depth, const CommandBuffer& buffer,
                               const ShaderPixelInputInfo& ps_input_info, uint32_t index_count,
                               uint32_t flags) {
	const auto& ctx  = buffer.GetRegisters();
	const auto& ucfg = buffer.GetUserConfig();
	if (!color.image_id) {
		return;
	}

	auto log_id = g_draw_state_log_count.fetch_add(1);
	if (log_id >= 192) {
		return;
	}

	const auto& cc             = ctx.GetColorControl();
	const auto& bc             = ctx.GetBlendControl(color.target_slot);
	const auto& dc             = ctx.GetDepthControl();
	const auto& vp             = ctx.GetScreenViewport();
	const auto& vp0            = vp.viewports[0];
	const auto& ps_resources   = ps_input_info.stage.program->info;
	const auto  sampled_images = std::count_if(
	    ps_resources.images.begin(), ps_resources.images.end(), [](const auto& image) {
		    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
	    });

	const auto extent = color.Extent();
	const auto sc     = calc_final_scissor(vp, ctx.GetScanModeControl(), extent, 0);

	LOGF(
	    "DrawTargetState[%u]: frame=%d %s target=%s addr=0x%010" PRIx64
	    " extent=%ux%u prim=%u index_count=%u flags=0x%08" PRIx32 " color_mask=0x%08" PRIx32
	    " cc_mode=%u cc_op=0x%02x"
	    " blend=%s src=%u dst=%u comb=%u ps_tex=%d sampled=%d storage=%d ps_kill=%s target_mode0=%u"
	    " depth_test=%s depth_write=%s depth_func=%u depth_clear=%s viewport=(%.1f,%.1f %.1fx%.1f) "
	    "scissor=(%d,%d)-(%d,%d)\n",
	    log_id, buffer.GetContext().GetGpu().GetFrameNum(), draw_name, RenderColorTypeName(color),
	    color.desc.info.data.address, extent.width, extent.height,
	    static_cast<uint32_t>(ucfg.GetPrimType()), index_count, flags, ctx.GetRenderTargetMask(),
	    cc.mode, cc.op,
	    bc.enable ? "true" : "false", bc.color_srcblend, bc.color_destblend, bc.color_comb_fcn,
	    static_cast<int>(ps_resources.images.size()), static_cast<int>(sampled_images),
	    static_cast<int>(ps_resources.images.size() - sampled_images),
	    ps_input_info.ps_pixel_kill_enable ? "true" : "false", ps_input_info.target_output_mode[0],
	    dc.z_enable ? "true" : "false", dc.z_write_enable ? "true" : "false", dc.zfunc,
	    depth.depth_clear_enable ? "true" : "false", vp0.xoffset - vp0.xscale,
	    vp0.yoffset - vp0.yscale, vp0.xscale * 2.0f, vp0.yscale * 2.0f, sc.left, sc.top, sc.right,
	    sc.bottom);

	LogMrtState(draw_name, buffer, ps_input_info);
}

static void LogDrawInputState(const CommandBuffer& buffer, const RenderColorInfo& color,
                              const ShaderVertexInputInfo& vs_input_info,
                              uint32_t index_type_and_size, uint32_t index_count,
                              const void* index_addr) {
	auto log_id = g_draw_input_log_count.fetch_add(1);
	if (log_id >= 64) {
		return;
	}

	LOGF("DrawInputState[%u]: frame=%d target=%s addr=0x%010" PRIx64
	     " index_type=%u index_count=%u index_addr=0x%016" PRIx64
	     " vs_resources=%d vs_buffers=%d\n",
	     log_id, buffer.GetContext().GetGpu().GetFrameNum(), RenderColorTypeName(color),
	     color.desc.info.data.address, index_type_and_size, index_count,
	     reinterpret_cast<uint64_t>(index_addr), vs_input_info.resources_num,
	     vs_input_info.buffers_num);

	for (int bi = 0; bi < vs_input_info.buffers_num; bi++) {
		const auto& b = vs_input_info.buffers[bi];
		LOGF("DrawInputState[%u]: vb[%d] addr=0x%010" PRIx64
		     " stride=%u records=%u fetch_index=%u\n",
		     log_id, bi, b.addr, b.stride, b.num_records, b.fetch_index);

		// Biased domain: b.addr is a guest address, never readable as a host pointer here.
		const auto* bytes = Common::GuestMemory::base != 0 ? nullptr : reinterpret_cast<const uint8_t*>(b.addr);
		if (bytes != nullptr && b.stride != 0) {
			const uint32_t records = std::min<uint32_t>(b.num_records, 4u);
			for (uint32_t rec = 0; rec < records; rec++) {
				const auto* rec_bytes = bytes + static_cast<uint64_t>(rec) * b.stride;
				const auto  dword_num = std::min<uint32_t>(b.stride / 4u, 12u);
				uint32_t    raw[12]   = {};
				float       flt[12]   = {};
				for (uint32_t i = 0; i < dword_num; i++) {
					std::memcpy(&raw[i], rec_bytes + i * 4u, sizeof(raw[i]));
					std::memcpy(&flt[i], rec_bytes + i * 4u, sizeof(flt[i]));
				}
				LOGF("DrawInputState[%u]: vb[%d].rec[%u] stride=%u dwords=%u raw=%08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
				     " f=(%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f)\n",
				     log_id, bi, rec, b.stride, dword_num, raw[0], raw[1], raw[2], raw[3], raw[4],
				     raw[5], raw[6], raw[7], raw[8], flt[0], flt[1], flt[2], flt[3], flt[4], flt[5],
				     flt[6], flt[7], flt[8]);

				for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
					const auto& r  = vs_input_info.resources[ai];
					const auto& rd = vs_input_info.resources_dst[ai];
					if (rd.buffer_index != bi) {
						continue;
					}
					const auto offset = static_cast<uint32_t>(r.Base48() - b.addr);
					if (offset + 4u <= b.stride &&
					    r.Format() == Prospero::BufferFormat::k8_8_8_8UNorm) {
						uint32_t packed = 0;
						std::memcpy(&packed, rec_bytes + offset, sizeof(packed));
						const auto r8 = (packed >> 0u) & 0xffu;
						const auto g8 = (packed >> 8u) & 0xffu;
						const auto b8 = (packed >> 16u) & 0xffu;
						const auto a8 = (packed >> 24u) & 0xffu;
						LOGF("DrawInputState[%u]: vb[%d].rec[%u].attr[%d] dst=v%d fmt=56 "
						     "rgba8=%02" PRIx32 "%02" PRIx32 "%02" PRIx32 "%02" PRIx32
						     " rgba=(%.3f,%.3f,%.3f,%.3f)\n",
						     log_id, bi, rec, ai, rd.register_start, r8, g8, b8, a8,
						     static_cast<double>(r8) / 255.0, static_cast<double>(g8) / 255.0,
						     static_cast<double>(b8) / 255.0, static_cast<double>(a8) / 255.0);
					}
				}
			}
		}

		for (int ai = 0; ai < vs_input_info.resources_num; ai++) {
			const auto& r  = vs_input_info.resources[ai];
			const auto& rd = vs_input_info.resources_dst[ai];
			if (rd.buffer_index != bi) {
				continue;
			}
			LOGF("DrawInputState[%u]: attr[%d] offset=%u dst=v%d regs=%d fetch_index=%u "
			     "sharp=%08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n",
			     log_id, ai, static_cast<uint32_t>(r.Base48() - b.addr), rd.register_start,
			     rd.registers_num, rd.fetch_index, r.fields[0], r.fields[1], r.fields[2], r.fields[3]);
		}
	}
}

static void UpdateGraphicsDynamicState(const CommandBuffer& buffer, DynamicState& dynamic_state,
                                       const ShaderVertexInputInfo& vs_input_info,
                                       const RenderDepthInfo& depth, const RenderState& rendering) {
	KYTY_PROFILER_FUNCTION();

	const auto& ctx = buffer.GetRegisters();
	const auto&        vp  = ctx.GetScreenViewport();
	const vk::Extent2D framebuffer_extent {rendering.width, rendering.height};
	const auto& outputs = vs_input_info.stage.program->info.outputs;
	const bool  indexed_viewports =
	    std::any_of(outputs.begin(), outputs.end(), [](const auto& output) {
		    return output.kind == ShaderRecompiler::IR::StageOutputKind::ViewportIndex;
	    });
	constexpr uint32_t viewport_slots = std::size(HW::ScreenViewport {}.viewports);
	std::array<vk::Viewport, viewport_slots> viewports {};
	std::array<vk::Rect2D, viewport_slots>   scissors {};
	const uint32_t viewport_count = indexed_viewports ? viewport_slots : 1;
	for (uint32_t i = 0; i < viewport_count; i++) {
		const auto& guest    = vp.viewports[i];
		auto&       viewport = viewports[i];
		if (ctx.GetClipControl().clip_disable) {
			const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
			viewport.width  = static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u));
			viewport.height = static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u));
		} else {
			viewport.x      = guest.xoffset - guest.xscale;
			viewport.y      = guest.yoffset - guest.yscale;
			viewport.width  = guest.xscale * 2.0f;
			viewport.height = guest.yscale * 2.0f;
		}
		viewport.minDepth =
		    guest.zoffset - (ctx.GetClipControl().dx_clip_space ? 0.0f : guest.zscale);
		viewport.maxDepth = guest.zscale + guest.zoffset;

		const auto final_scissor =
		    calc_final_scissor(vp, ctx.GetScanModeControl(), framebuffer_extent, i);
		auto& scissor  = scissors[i];
		scissor.offset = {final_scissor.left, final_scissor.top};
		scissor.extent = {static_cast<uint32_t>(final_scissor.right - final_scissor.left),
		                  static_cast<uint32_t>(final_scissor.bottom - final_scissor.top)};
		if (viewport.width == 0.0f) {
			// Keep empty slots at their guest index; Vulkan requires a positive viewport width.
			viewport.width = 1.0f;
			scissor.extent = {0, 0};
		}
	}
	dynamic_state.SetViewports(std::span {viewports}.first(viewport_count));
	dynamic_state.SetScissors(std::span {scissors}.first(viewport_count));

	float line_width = ctx.GetLineWidth();
	if (line_width != 1.0f) {
		static bool logged = false;
		if (!logged) {
			LOGF("Render: temporary: clamping Vulkan line width %f to 1.0 because wideLines is "
			     "not enabled\n",
			     line_width);
			logged = true;
		}
		line_width = 1.0f;
	}
	dynamic_state.SetLineWidth(line_width);
	const auto&      blend = ctx.GetBlendColor();
	const std::array blend_constants {blend.red, blend.green, blend.blue, blend.alpha};
	dynamic_state.SetBlendConstants(blend_constants);
	dynamic_state.SetDepthTestEnabled(depth.depth_test_enable);
	dynamic_state.SetDepthWriteEnabled(depth.depth_write_enable);
	dynamic_state.SetDepthCompareOp(depth.depth_compare_op);
#if !defined(__APPLE__)
	dynamic_state.SetDepthBoundsTestEnabled(depth.depth_bounds_test_enable);
	if (depth.depth_bounds_test_enable) {
		// Without VK_EXT_depth_range_unrestricted the bounds must lie in [0, 1].
		dynamic_state.SetDepthBounds(std::clamp(ctx.GetDepthBoundsMin(), 0.0f, 1.0f),
		                             std::clamp(ctx.GetDepthBoundsMax(), 0.0f, 1.0f));
	}
#endif

	const auto& mode              = ctx.GetModeControl();
	const auto& poly_offset       = ctx.GetPolyOffset();
	const bool  use_front         = mode.poly_offset_front_enable && !mode.cull_front;
	const bool  use_back          = mode.poly_offset_back_enable && !mode.cull_back;
	const bool  depth_bias_enable = use_front || use_back;
	dynamic_state.SetDepthBiasEnabled(depth_bias_enable);
	if (depth_bias_enable) {
		// Vulkan has one bias for both faces. Prefer a visible front face when both are enabled.
		const float guest_constant_factor =
		    use_front ? poly_offset.front_offset : poly_offset.back_offset;
		const float constant_factor = ConvertPolygonOffsetConstantFactor(
		    guest_constant_factor, poly_offset, depth.desc.view_info.format);
		const float slope_factor =
		    (use_front ? poly_offset.front_scale : poly_offset.back_scale) / 16.0f;
		dynamic_state.SetDepthBias(constant_factor, poly_offset.clamp, slope_factor);
	}

	// Rect lists are drawn without culling.
	vk::CullModeFlags cull_mode {};
	if (!Prospero::IsRectList(buffer.GetUserConfig().GetPrimType())) {
		if (mode.cull_front) {
			cull_mode |= vk::CullModeFlagBits::eFront;
		}
		if (mode.cull_back) {
			cull_mode |= vk::CullModeFlagBits::eBack;
		}
	}
	dynamic_state.SetCullMode(cull_mode);
	dynamic_state.SetFrontFace(mode.face ? vk::FrontFace::eClockwise
	                                     : vk::FrontFace::eCounterClockwise);

	dynamic_state.SetStencilTestEnabled(depth.stencil_test_enable);
	if (depth.stencil_test_enable) {
		const auto& front = depth.stencil_front;
		const auto& back  = depth.stencil_back;
		dynamic_state.SetStencilOps({front.failOp, front.passOp, front.depthFailOp, front.compareOp},
		                            {back.failOp, back.passOp, back.depthFailOp, back.compareOp});
		dynamic_state.SetStencilCompareMasks(front.compareMask, back.compareMask);
		dynamic_state.SetStencilWriteMasks(front.writeMask, back.writeMask);
		dynamic_state.SetStencilReferences(front.reference, back.reference);
	}
}

static bool DrawHasValidVertexShader(const HW::Shader& sh_ctx) {

	const auto& vs = sh_ctx.GetVs();
	return vs.es_regs.data_addr != 0;
}

struct DrawCallInfo {
	bool     indexed        = true;
	uint32_t index_count    = 0;
	uint32_t instance_count = 0;

	[[nodiscard]] const char* Name() const { return indexed ? "DrawIndex" : "DrawIndexAuto"; }
};

static vk::ImageAspectFlags DepthLoadClearAspects(const RenderDepthInfo& depth, bool meta_clear) {
	vk::ImageAspectFlags aspects;
	if (depth.depth_clear_enable || depth.guest_htile_clear ||
	    (meta_clear && (depth.desc.view_info.aspect & vk::ImageAspectFlagBits::eDepth)))
		aspects |= vk::ImageAspectFlagBits::eDepth;
	if (depth.stencil_clear_enable || (meta_clear && depth.desc.info.metadata.stencil_compressed))
		aspects |= vk::ImageAspectFlagBits::eStencil;
	return aspects;
}

static bool KeepDepthAttachmentLayout() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_DEPTH_LAYOUT_KEEP");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// Indirect mesh-emulated draws read their records on the GPU, from a task shader (upstream
// abc509d3), instead of the CPU reading each record: KYTY_MESH_INDIRECT_GPU, meshIndirectPolicy.h.
static MeshIndirect::Mode MeshIndirectGpuMode() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<MeshIndirect::Mode>(Common::Once(mode_once, [] {
		return static_cast<int64_t>(MeshIndirect::ParseMode(std::getenv("KYTY_MESH_INDIRECT_GPU")));
	}));
}

bool MeshIndirectGpuEnabled() {
	return MeshIndirectGpuMode() != MeshIndirect::Mode::Never;
}

bool MeshIndirectGpuDue() {
	static std::atomic<int64_t> min_frame_us_once {Common::OnceUnset};
	const auto min_frame_us = static_cast<uint64_t>(Common::Once(min_frame_us_once, [] {
		const char* value = std::getenv("KYTY_MESH_INDIRECT_GPU_MIN_FRAME_MS");
		return static_cast<int64_t>(value != nullptr ? std::strtoull(value, nullptr, 10) * 1000ull
		                                             : CpPipeline::SlowFrameUs);
	}));
	return MeshIndirect::GpuDue(MeshIndirectGpuMode(), PerfStats::RecentFrameUs(), min_frame_us) &&
	       !PerfStats::AbOff("mesh_indirect_gpu");
}

// Indirect draws of plain vertex shaders whose packet patches the base vertex or first instance
// into user data read GPU-written records on the GPU (upstream a5b3673a) instead of the CPU
// waiting for them. Default on; KYTY_INDIRECT_DRAW_GPU=0 restores the CPU walk.
bool IndirectDrawGpuEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_INDIRECT_DRAW_GPU");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// The same for the local shader of tessellated draws (patched HS user data); default on with
// KYTY_INDIRECT_DRAW_GPU, KYTY_INDIRECT_DRAW_GPU_TESS=0 keeps their CPU walk.
bool IndirectDrawGpuTessEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_INDIRECT_DRAW_GPU_TESS");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// KYTY_DRAW_WRITE_CHAIN=0 restores one pass and one pair of barriers per buffer-writing draw.
static bool DrawWriteChaining() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DRAW_WRITE_CHAIN");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// The render area must lie inside every attachment. The guest extent comes from discovery, the
// attachment is a view of a cache image: should the image be smaller (an alias of a transient
// pool recreated at another size), rendering the guest extent would write past it. Bounded to the
// image, and logged.
// From usa-ratt's fork (15cddeb, "bound the render area to attachment images").
static vk::Extent2D ClampToBacking(const Image& image, uint32_t base_level, vk::Extent2D extent,
                                   uint64_t address, const char* kind) {
	vk::Extent2D backing {std::max(image.info.extent.width >> base_level, 1u),
	                      std::max(image.info.extent.height >> base_level, 1u)};
	if (image.backing.image != nullptr) {
		// What was really allocated, which can differ from what the cache believes.
		backing.width  = std::min(backing.width, std::max(image.backing.extent.width >> base_level, 1u));
		backing.height = std::min(backing.height, std::max(image.backing.extent.height >> base_level, 1u));
	}
	if (backing.width >= extent.width && backing.height >= extent.height) {
		return extent;
	}
	static std::atomic<uint32_t> reports {0};
	if (reports.fetch_add(1, std::memory_order_relaxed) < 32u) {
		std::printf("Render target: %s 0x%016" PRIx64 " is %ux%u but its image is %ux%u (level %u): "
		     "render area bounded to the image\n",
		     kind, address, extent.width, extent.height, backing.width, backing.height,
		     base_level);
		std::fflush(stdout);
	}
	return {std::min(extent.width, backing.width), std::min(extent.height, backing.height)};
}

// The same for array layers: a layered pass (a shadow cascade, say) over more layers than the image has
// writes past its end. Bounded to the image, and logged.
static uint32_t ClampLayersToBacking(const Image& image, uint32_t base_layer, uint32_t layer_count,
                                     uint64_t address, const char* kind) {
	if (image.backing.image == nullptr) {
		return layer_count;
	}
	// Fork: a volume image has one array layer and renders its depth slices as layers (2D-array view).
	const uint32_t total     = std::max(image.backing.layers, image.backing.extent.depth);
	const uint32_t available = total > base_layer ? total - base_layer : 1u;
	if (layer_count <= available) {
		return layer_count;
	}
	static std::atomic<uint32_t> reports {0};
	if (reports.fetch_add(1, std::memory_order_relaxed) < 32u) {
		std::printf("Render target: %s 0x%016" PRIx64 " renders %u layers from layer %u but its image has %u: "
		            "layers bounded to the image\n",
		            kind, address, layer_count, base_layer, total);
		std::fflush(stdout);
	}
	return available;
}

RenderState RenderExecutor::AcquireRenderTargets(CommandBuffer& buffer, RenderColorInfo* colors,
                                                 uint32_t color_count, RenderDepthInfo& depth,
                                                 vk::ImageAspectFlags& feedback_aspects,
                                                 std::span<PreparedBindings* const> stages) {
	EXIT_IF(colors == nullptr || color_count > RENDER_COLOR_ATTACHMENTS_MAX);
	feedback_aspects = {};
	auto&       cache = m_context.GetTextureCache();
	RenderState state {};
	state.width                 = std::numeric_limits<uint32_t>::max();
	state.height                = std::numeric_limits<uint32_t>::max();
	state.num_layers            = std::numeric_limits<uint32_t>::max();
	state.num_color_attachments = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		auto& target = colors[i];
		EXIT_IF(!target.image_id);
		const auto image_view = cache.FindRenderTarget(target.image_id, target.desc);
		auto&      image      = cache.GetImage(target.image_id);
		EXIT_IF(image.backing.samples != target.desc.info.samples || image_view == nullptr);
		const auto& view   = target.desc.view_info;
		const auto  layout = image.binding.is_bound ? vk::ImageLayout::eGeneral
		                                            : vk::ImageLayout::eColorAttachmentOptimal;
		image.binding.attachment_layout = layout;
		image.binding.attachment_access =
		    vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
		image.Transit(layout, image.binding.attachment_access,
		              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
		                                     view.layer_count},
		              buffer.Handle());
		const auto extent = ClampToBacking(image, view.base_level, target.Extent(),
		                                   target.desc.info.data.address, "color");
		state.width             = std::min(state.width, extent.width);
		state.height            = std::min(state.height, extent.height);
		state.num_layers        = std::min(state.num_layers,
		                                   ClampLayersToBacking(image, view.base_layer, view.layer_count,
		                                                        target.desc.info.data.address, "color"));
		state.num_color_attachments = std::max(state.num_color_attachments, target.target_slot + 1);
		auto& attachment            = state.color_attachments[target.target_slot];
		attachment.image_view   = image_view;
		attachment.image_layout = layout;
		if (target.merged_slots != 0 || target.pass_slots != 0) {
			static std::atomic_uint log_count = 0;
			if (log_count.fetch_add(1, std::memory_order_relaxed) < 64) {
				LOGF("AliasedColorTargets: attachment slot=%u merged=0x%x passes=0x%x image=%u VkImage=%p "
				     "VkImageView=%p mip=%u+%u layer=%u+%u\n",
				     target.target_slot, target.merged_slots, target.pass_slots, target.image_id.index,
				     static_cast<void*>(static_cast<VkImage>(image.backing.image)),
				     static_cast<void*>(static_cast<VkImageView>(image_view)), view.base_level,
				     view.level_count, view.base_layer, view.layer_count);
			}
		}
	}
	// Metal rejects attachments that overlap; unmerged aliases must not reach it.
	for (uint32_t i = 0; i < color_count; i++) {
		for (uint32_t j = i + 1; j < color_count; j++) {
			const auto& a = colors[i].desc.view_info;
			const auto& b = colors[j].desc.view_info;
			if (colors[i].image_id == colors[j].image_id &&
			    a.base_level < b.base_level + b.level_count &&
			    b.base_level < a.base_level + a.level_count &&
			    a.base_layer < b.base_layer + b.layer_count &&
			    b.base_layer < a.base_layer + a.layer_count) {
				EXIT("color attachments overlap: slots %u and %u share image %u "
				     "(mip %u+%u/%u+%u, layer %u+%u/%u+%u)\n",
				     colors[i].target_slot, colors[j].target_slot, colors[i].image_id.index,
				     a.base_level, a.level_count, b.base_level, b.level_count, a.base_layer,
				     a.layer_count, b.base_layer, b.layer_count);
			}
		}
	}
	if (depth.image_id) {
		// KYTY_REFRESH_PROF: whether this draw writes the stencil plane FindDepthTarget marks GPU-modified. The load clears are
		// set below: a register clear counts here, an HTile clear (which may expand stencil) stays unknown.
		const RefreshProf::ThreadMark stencil_mark(RefreshProf::t_draw_stencil,
		                                           depth.stencil_clear_enable || (depth.AttachmentWriteAspects() & vk::ImageAspectFlagBits::eStencil) ? RefreshProf::StencilWritten
		                                           : depth.desc.info.metadata.kind == ImageMetadataKind::Htile                                          ? RefreshProf::StencilUnknown
		                                                                                                                                                : RefreshProf::StencilUnwritten);
		depth.desc.info.metadata.clear_word = std::bit_cast<uint32_t>(depth.depth_clear_value);
		// The image keeps the clear value for pending HTile clears applied outside a depth bind.
		const auto  image_view = cache.FindDepthTarget(depth.image_id, depth.desc);
		// Apply pending clears to compressed stencil as well as depth, on every layer the view
		// renders: all pending clear at load, only some are cleared here.
		const auto aspects      = depth.desc.view_info.aspect;
		auto       meta_aspects = aspects;
		if (!depth.desc.info.metadata.stencil_compressed) {
			meta_aspects &= ~vk::ImageAspectFlags {vk::ImageAspectFlagBits::eStencil};
		}
		depth.load_clear_aspects = DepthLoadClearAspects(depth, false);
		vk::ImageAspectFlags htile_clears;
		if (depth.guest_htile_clear) {
			htile_clears = vk::ImageAspectFlagBits::eDepth;
		}
		const auto meta_layers = std::min(state.num_layers, depth.desc.view_info.layer_count);
		// A load clear in a pass rendering fewer layers than the view also cleared the other
		// layers (seen on AMD): use it only when the pass renders the whole view.
		if (cache.ConsumeMetaClears(buffer, depth.image_id, depth.desc.view_info.base_layer, meta_layers,
		                            meta_aspects, {depth.depth_clear_value, depth.stencil_clear_value},
		                            meta_layers == depth.desc.view_info.layer_count)) {
			depth.load_clear_aspects |= meta_aspects;
			htile_clears |= meta_aspects;
		}
		auto& image = cache.GetImage(depth.image_id);
		EXIT_IF(image_view == nullptr || image.backing.samples != depth.desc.info.samples);
		const auto draw_writes = depth.AttachmentWriteAspects();
		vk::ImageAspectFlags sampled_aspects;
		for (const auto* stage: stages) {
			for (const auto& binding: stage->images) {
				// A first-sample binding reads a copy.
				if (binding.image_id != depth.image_id || binding.first_sample ||
				    binding.desc.type != TextureCache::BindingType::Texture) continue;
				const auto native =
				    std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
				EXIT_IF(native == image.views.end());
				sampled_aspects |= native->info.aspect;
				feedback_aspects |= DepthFeedbackAspects(draw_writes, depth.desc.view_info,
				                                         native->info);
			}
		}
		if (feedback_aspects && !m_context.GetGraphics().attachment_feedback_loop_enabled) {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("depth attachment feedback loop is not supported by the host\n");
			}
		}
		auto layout = depth_attachment_layout(depth);
		// KYTY_DEPTH_LAYOUT_KEEP=0 disables. Consecutive draws toggle depth or stencil writes, and
		// each toggle changed the attachment layout: a barrier and a rendering restart. A draw that
		// does not sample the target keeps its current attachment layout when that layout lets the
		// attachment write every aspect this draw writes.
		if (!sampled_aspects && KeepDepthAttachmentLayout() &&
		    image.backing.subresource_states.empty()) {
			const auto current  = DepthAttachmentWritableAspects(image.backing.state.layout);
			const auto required = DepthAttachmentWritableAspects(layout);
			if (current && required && (*required & ~*current) == vk::ImageAspectFlags {}) {
				layout = image.backing.state.layout;
			}
		}
		if (sampled_aspects & ~DepthReadableAspects(layout)) {
			layout = m_context.GetGraphics().attachment_feedback_loop_enabled
			             ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
			             : vk::ImageLayout::eGeneral;
		}
		// The attachment store writes even when guest depth/stencil tests do not.
		const auto access = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
		                    vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
		image.binding.attachment_layout = layout;
		image.binding.attachment_access = access;
		const auto& view                = depth.desc.view_info;
		image.Transit(layout, access,
		              ImageSubresourceRange {view.base_level, view.level_count, view.base_layer,
		                                     view.layer_count},
		              buffer.Handle());
		const auto depth_extent =
		    ClampToBacking(image, view.base_level,
		                   {depth.desc.info.extent.width, depth.desc.info.extent.height},
		                   depth.desc.info.data.address, "depth");
		state.width  = std::min(state.width, depth_extent.width);
		state.height = std::min(state.height, depth_extent.height);
		state.num_layers          = std::min(state.num_layers,
		                                     ClampLayersToBacking(image, view.base_layer, view.layer_count,
		                                                          depth.desc.info.data.address, "depth"));
		// An HTile clear covers whole layers; a register clear only reaches the draw's scissor.
		// shortcut: viewport 0's scissor, take each viewport's when a clear draw selects others.
		const auto& regs = buffer.GetRegisters();
		const auto  rect = calc_final_scissor(regs.GetScreenViewport(), regs.GetScanModeControl(),
		                                      {state.width, state.height}, 0);
		depth.rect_clear_aspects = {};
		if (rect.left > 0 || rect.top > 0 || rect.right < static_cast<int>(state.width) ||
		    rect.bottom < static_cast<int>(state.height)) {
			depth.rect_clear_aspects = depth.load_clear_aspects & ~htile_clears;
			depth.clear_rect.offset  = vk::Offset2D {rect.left, rect.top};
			depth.clear_rect.extent  = vk::Extent2D {static_cast<uint32_t>(std::max(rect.right - rect.left, 0)),
			                                         static_cast<uint32_t>(std::max(rect.bottom - rect.top, 0))};
		}
		const auto load_clears = depth.load_clear_aspects & ~depth.rect_clear_aspects;
		if (load_clears & vk::ImageAspectFlagBits::eDepth) {
			image.depth_clear_seq = image.gpu_write_seq;
		}
		auto&      attachment     = state.depth_stencil_attachment;
		attachment.image_view     = image_view;
		attachment.image_layout   = layout;
		attachment.clear_value[0] =
		    std::bit_cast<uint32_t>(HostDepthClear(image.backing.format, depth.depth_clear_value));
		attachment.clear_value[1] = depth.stencil_clear_value;
		attachment.has_depth      = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eDepth);
		attachment.depth_clear =
		    static_cast<bool>(load_clears & vk::ImageAspectFlagBits::eDepth);
		attachment.has_stencil    = static_cast<bool>(aspects & vk::ImageAspectFlagBits::eStencil);
		attachment.stencil_clear =
		    static_cast<bool>(load_clears & vk::ImageAspectFlagBits::eStencil);
	}
	if (color_count == 0 && !depth.image_id) {
		const auto& limits = buffer.GetGraphics().GetPhysicalDeviceProperties().limits;
		state.width        = limits.maxFramebufferWidth;
		state.height       = limits.maxFramebufferHeight;
	}
	if (state.num_layers == std::numeric_limits<uint32_t>::max()) {
		state.num_layers = 1;
	}
	EXIT_IF(state.width == 0 || state.height == 0 || state.num_layers == 0 ||
	        state.width == std::numeric_limits<uint32_t>::max() ||
	        state.height == std::numeric_limits<uint32_t>::max());
	return state;
}

enum class CbColorMode : uint8_t {
	Disable            = 0,
	Normal             = 1,
	EliminateFastClear = 2,
	Resolve            = 3,
	FmaskDecompress    = 5,
	DccDecompress      = 6,
};

bool RenderExecutor::ConsumeMetadataColorOperation(CommandBuffer& buffer) {
	const auto& ctx  = buffer.GetRegisters();
	const auto  mode = ctx.GetColorControl().mode;
	if (mode == static_cast<uint8_t>(CbColorMode::EliminateFastClear)) {
		// FCE can precede any ordinary draw. Discover the target to materialize its native
		// clear metadata before the expanded image is sampled.
		RenderColorInfo target {};
		ResolveRenderColorTarget(buffer, target, 0, true);
		return true;
	}
	// Metadata/decompression shaders must not export colors into the expanded image.
	return mode == static_cast<uint8_t>(CbColorMode::FmaskDecompress) ||
	       mode == static_cast<uint8_t>(CbColorMode::DccDecompress);
}

// vertex_offset is the first vertex of non-indexed draws.
struct DrawEmitInfo {
	int32_t          vertex_offset  = 0;
	uint32_t         first_instance = 0;
	DrawIndirectArgs indirect;
};

// An index buffer size left at its maximum bounds nothing: from UNBOUNDED_INDEX_SIZE on, an indirect
// draw uses the mapped memory behind the index base, up to these sizes.
static constexpr uint64_t UNBOUNDED_INDEX_SIZE     = uint64_t {1} << 30u;
static constexpr uint64_t INDEX_SIZE_IF_UNBOUNDED  = uint64_t {256} * 1024 * 1024;
static constexpr uint64_t INDEX8_SIZE_IF_UNBOUNDED = uint64_t {16} * 1024 * 1024;

// The groups per launch axis every Vulkan driver must support. A driver can report more and still draw
// nothing for a longer row (upstream PR 2931: an RDNA2 iGPU reports 4294967295).
static constexpr uint32_t REQUIRED_MESH_GROUP_COUNT = 65535;

// The task shader's inputs for an indirect mesh draw: Params in gpu_mesh_indirect.task.
struct MeshTaskParams {
	vk::DeviceAddress records        = 0;
	vk::DeviceAddress index_address  = 0;
	uint32_t          stride         = 0;
	uint32_t          index_size     = 0;
	uint32_t          index_limit    = 0;
	uint32_t          primitive_size = 0;
	uint32_t          group_step     = 0;
	uint32_t          max_groups     = 0;
	uint32_t          max_instances  = 0;
	uint32_t          max_total      = 0;
};

struct DrawIndexBufferSource {
	uint64_t    address            = 0;
	const void* host_data          = nullptr;
	uint64_t    size               = 0;
	uint32_t    guest_element_size = 0;
	bool        host_indices32     = false; // host_data holds 32-bit indices, whatever the guest size
};

struct PreparedIndexBuffer {
	vk::Buffer     buffer = nullptr;
	vk::DeviceSize offset = 0;
	vk::IndexType  type   = vk::IndexType::eUint16;
};

static uint64_t VertexBufferDescriptorSize(int binding, const ShaderVertexInputInfo& info) {
	const auto& buffer = info.buffers[binding];
	if (buffer.stride != 0 || buffer.num_records == 0) {
		return static_cast<uint64_t>(buffer.stride) * buffer.num_records;
	}

	uint64_t size = 0;
	for (int i = 0; i < info.resources_num; i++) {
		if (info.resources_dst[i].buffer_index != binding) {
			continue;
		}
		const auto& resource = info.resources[i];
		// RDNA2 OOB_SELECT=2 only checks NumRecords != 0. A constant attribute still
		// fetches its entire format; NumRecords is not a byte count in this mode.
		const uint64_t extent = resource.OutOfBounds() == 2
		                            ? resource.Base48() - buffer.addr +
		                                  ShaderRecompiler::Format::GetFormatInfo(resource.Format()).byte_size
		                            : buffer.num_records;
		size = std::max(size, extent);
	}
	return size;
}

struct VertexBufferRange {
	uint64_t base_address;
	uint64_t requested_end;
	uint64_t acquired_end;
	Buffer*  buffer;
	uint64_t offset;
	bool     fitted = false; // acquired_end cut by the device buffer limit (FitWindow)

	[[nodiscard]] uint64_t RequestedSize() const { return requested_end - base_address; }
};

struct PreparedVertexBuffers {
	static constexpr uint32_t MaxBuffers = ShaderVertexInputInfo::RES_MAX;

	// Filled only up to count.
	std::array<vk::Buffer, MaxBuffers>     buffers;
	std::array<vk::DeviceSize, MaxBuffers> offsets;
	std::array<vk::DeviceSize, MaxBuffers> sizes;
	uint32_t                               count = 0;
};

static void AcquireVertexBuffers(CommandBuffer& buffer, const ShaderVertexInputInfo& vs_input_info,
                                 PreparedVertexBuffers& prepared) {
	EXIT_IF(vs_input_info.buffers_num < 0 ||
	        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX);

	// Collect the non-empty guest vertex ranges.
	std::array<uint64_t, ShaderVertexInputInfo::RES_MAX>          sizes;
	std::array<VertexBufferRange, ShaderVertexInputInfo::RES_MAX> ranges;
	uint32_t                                                      range_count = 0;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = VertexBufferDescriptorSize(i, vs_input_info);
		sizes[i]           = size;
		if (size == 0) {
			continue;
		}
		if (vertex.addr == 0 || size > UINT64_MAX - vertex.addr) {
			EXIT("invalid vertex buffer range: addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
			     vertex.addr, size);
		}
		ranges[range_count++] = {.base_address = vertex.addr, .requested_end = vertex.addr + size};
	}

	std::sort(ranges.begin(), ranges.begin() + range_count,
	          [](const VertexBufferRange& left, const VertexBufferRange& right) {
		          return left.base_address < right.base_address;
	          });

	// Merge overlapping or touching ranges in place before acquiring host buffers.
	uint32_t merged_count = 0;
	for (uint32_t i = 0; i < range_count; i++) {
		const auto& range = ranges[i];
		if (merged_count != 0 && ranges[merged_count - 1].requested_end >= range.base_address) {
			auto& merged         = ranges[merged_count - 1];
			merged.requested_end = std::max(merged.requested_end, range.requested_end);
			continue;
		}
		ranges[merged_count++] = range;
	}
	const auto merged_ranges = std::span(ranges).first(merged_count);

	auto&                 cache = buffer.GetContext().GetBufferCache();
	const LateRead::Scope late_read(LateRead::Site::Vertex);
	for (auto& range: merged_ranges) {
		// PPSA20298
		// A vertex buffer the game names before the region is backed is not an error: on the
		// hardware an unbacked range reads zero and drops writes, so binding nothing reproduces it.
		const auto mapped =
		    Libs::LibKernel::Memory::TryClampRangeSize(range.base_address, range.RequestedSize());
		const auto size = cache.FitWindow(range.base_address, mapped);
		range.fitted    = size < mapped;
		if (size == 0) {
			static std::atomic<uint32_t> reported = 0;
			if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
				LOGF("PreparedVertexBuffers: vertex buffer range outside mapped memory: "
				     "base=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
				     range.base_address, range.RequestedSize());
			}
			range.acquired_end = range.base_address;
			continue;
		}
		range.acquired_end = range.base_address + size;
		if (const auto owner=buffer.GetContext().GuestComputeOwner(); owner && owner->StagesPm4Read(range.base_address,size)) {
			range.offset=range.base_address%16;
			range.buffer=cache.StageGuestPm4Read(range.base_address,size,range.offset);
			if (!range.buffer) EXIT("GUEST_DRAW_REFUSED phase=pm4_vertex_snapshot\n");
		} else std::tie(range.buffer, range.offset) = cache.ObtainBuffer(range.base_address, size, false);
	}

	// Rebuild slot bindings, offsetting non-empty slots into their acquired merged range.
	prepared.count         = static_cast<uint32_t>(vs_input_info.buffers_num);
	vk::Buffer null_buffer = nullptr;
	for (int i = 0; i < vs_input_info.buffers_num; i++) {
		const auto& vertex = vs_input_info.buffers[i];
		const auto  size   = sizes[i];
		// A slot in a merged range with nothing mapped at its base binds nothing, like size 0.
		const bool unbacked = std::any_of(
		    merged_ranges.begin(), merged_ranges.begin() + merged_count,
		    [&](const VertexBufferRange& value) {
			    return value.acquired_end == value.base_address &&
			           vertex.addr >= value.base_address && vertex.addr < value.requested_end;
		    });
		if (size == 0 || unbacked) {
			if (null_buffer == nullptr) {
				null_buffer = cache.GetBuffer(NULL_BUFFER_ID).Handle();
			}
			prepared.buffers[i] = null_buffer;
			prepared.offsets[i] = 0;
			prepared.sizes[i]   = 0;
			continue;
		}

		// A slot of a range fitted to the device buffer limit may start past the cut.
		const auto range = std::ranges::find_if(merged_ranges, [&](const VertexBufferRange& value) {
			return vertex.addr >= value.base_address &&
			       vertex.addr < (value.fitted ? value.requested_end : value.acquired_end);
		});
		if (range == merged_ranges.end()) {
			EXIT("vertex buffer address is outside the acquired range: addr=0x%016" PRIx64 "\n",
			     vertex.addr);
		}
		// A slot crossing the cut of a range fitted to the device buffer limit gets its own fitted
		// window (a range cut at the mapped end still cuts its slots there).
		if (range->fitted && size > range->acquired_end - std::min(vertex.addr, range->acquired_end)) {
			const auto fitted = cache.FitWindow(
			    vertex.addr, Libs::LibKernel::Memory::TryClampRangeSize(vertex.addr, size));
			if (fitted == 0) {
				prepared.buffers[i] = cache.GetBuffer(NULL_BUFFER_ID).Handle();
				prepared.offsets[i] = 0;
				prepared.sizes[i]   = 0;
				continue;
			}
			const auto [own_buffer, own_offset] = cache.ObtainBuffer(vertex.addr, fitted, false);
			prepared.buffers[i]                 = own_buffer->Handle();
			prepared.offsets[i]                 = own_offset;
			prepared.sizes[i]                   = fitted;
			continue;
		}

		prepared.buffers[i] = range->buffer->Handle();
		prepared.offsets[i] = range->offset + vertex.addr - range->base_address;
		prepared.sizes[i]   = std::min(size, range->acquired_end - vertex.addr);
	}
}

static bool GetDrawTopology(const HW::UserConfig& ucfg, vk::PrimitiveTopology& topology) {

	topology = vk::PrimitiveTopology::ePointList;

	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kNone: return false;
		case Prospero::PrimitiveType::kPointList:
			topology = vk::PrimitiveTopology::ePointList;
			break;
		case Prospero::PrimitiveType::kLineList: topology = vk::PrimitiveTopology::eLineList; break;
		case Prospero::PrimitiveType::kLineStrip:
			topology = vk::PrimitiveTopology::eLineStrip;
			break;
		case Prospero::PrimitiveType::kTriList:
			topology = vk::PrimitiveTopology::eTriangleList;
			break;
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kPolygon:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		case Prospero::PrimitiveType::kTriStrip:
			topology = vk::PrimitiveTopology::eTriangleStrip;
			break;
		case Prospero::PrimitiveType::kPatch:
			if (!Config::TessellationEnabled()) return false;
			[[fallthrough]];
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kRectListLegacy:
			topology = vk::PrimitiveTopology::ePatchList;
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			topology = vk::PrimitiveTopology::eTriangleFan;
			break;
		default: {
			static std::atomic_bool logged = false;
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				std::printf("Skipping draw with unknown primitive type: %u\n",
				            static_cast<uint32_t>(ucfg.GetPrimType()));
			}
			return false;
		}
	}

	return true;
}

// KYTY_PERF_STATS: once per draw, drawn or skipped ("PERF tess" line).
static void NotePatchDraw(const HW::UserConfig& ucfg) {
	if (ucfg.GetPrimType() == Prospero::PrimitiveType::kPatch) {
		PerfStats::Add(PerfStats::Counter::PatchDraws, 1);
	}
}

// A restart value of the game's own, which the host does not know, is replaced in `rewritten`: 32-bit
// indices with the host's marker, so that a real 0xff or 0xffff index stays an index.
static bool ResolvePrimitiveRestart(const CommandBuffer& buffer, const DrawIndexBufferSource& source,
                                    std::vector<uint32_t>& rewritten) {
	const auto control = buffer.GetUserConfig().GetPrimitiveResetControl();
	EXIT_NOT_IMPLEMENTED((control & ~0x3u) != 0);
	if ((control & 0x1u) == 0) {
		return false;
	}
	switch (buffer.GetUserConfig().GetPrimType()) {
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip: break;
		default: return false;
	}

	const auto element_size = source.guest_element_size;
	const auto index_mask   = UINT32_MAX >> ((4 - element_size) * 8);
	const auto reset_index  = buffer.GetRegisters().GetPrimitiveResetIndex();
	if ((control & 0x2u) != 0 && (reset_index & ~index_mask) != 0) {
		return false;
	}
	const auto restart_index = reset_index & index_mask;
	if (restart_index == index_mask) {
		// Use native restart; the 8-bit path widens its marker to 0xffff.
		return true;
	}

	// A game can set a custom reset value without using it in the index buffer.
	// Keep restart off in that case, and the guest's index buffer.
	// Scan before preparing draw resources: readback can restart the command buffer.
	EXIT_NOT_IMPLEMENTED(source.address == 0);
	// Biased domain: the indices exist only as the draw's lease copy, taken after this point.
	if (Common::GuestMemory::base != 0) EXIT("GUEST_DRAW_REFUSED phase=index_restart reset=%x mask=%x\n", reset_index, index_mask);
	const auto* indices = reinterpret_cast<const uint8_t*>(source.address);
	EXIT_NOT_IMPLEMENTED(Libs::LibKernel::Memory::ClampRangeSize(source.address, source.size) !=
	                     source.size);
	const auto read = [&](uint64_t offset) {
		uint32_t index = 0;
		std::memcpy(&index, indices + offset, element_size);
		return index;
	};
	uint64_t found = 0;
	while (found < source.size && read(found) != restart_index) {
		found += element_size;
	}
	if (found >= source.size) {
		return false;
	}
	rewritten.reserve(source.size / element_size);
	for (uint64_t offset = 0; offset < source.size; offset += element_size) {
		const auto index = read(offset);
		// A real index equal to the host's 32-bit marker has no host form.
		EXIT_NOT_IMPLEMENTED(index == UINT32_MAX);
		rewritten.push_back(index == restart_index ? UINT32_MAX : index);
	}
	return true;
}

bool DrawUsesSingleSample(std::span<const RenderColorInfo> colors, const RenderDepthInfo& depth,
                          const HW::AaConfig& aa_config) {
	bool single_sample = std::ranges::all_of(
	    colors, [](const auto& color) { return color.desc.info.samples == 1u; });
	if (depth.image_id) {
		return single_sample && depth.desc.info.samples == 1u;
	}
	return colors.empty() ? render_sample_count(aa_config.msaa_num_samples) == 1u : single_sample;
}

// Selects the draw's shader programs (PipelineCache::GetGraphicsPrograms). Slots bound to
// identical CB registers that the PS really exports share one attachment: the pixel program is
// then selected again with the merge.
// `first`: the draw's first lookup, whose caller skips the draw without a vertex program
// (KYTY_TESS_PRETRANSLATE may then leave new tessellation stages to workers); re-lookups find them.
static void RefreshShaders(CommandBuffer& buffer, DrawRenderState& state, bool single_sample,
                           bool first = false) {
	auto& ctx            = buffer.GetRegisters();
	auto& pipeline_cache = buffer.GetContext().GetPipelineCache();
	state.ps_input_info  = {};
	state.mrt_mask       = 0;
	state.aliased_passes = 0;
	pipeline_cache.GetGraphicsPrograms(buffer, state, single_sample, nullptr, first);
	// A skipped vertex program (host mesh limits) leaves the pixel program unselected.
	if (!state.ps_active || !state.vertex_info[0].stage) {
		return;
	}
	uint32_t exported = 0;
	for (const auto& output: state.ps_input_info.stage.program->info.outputs) {
		if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt) {
			exported |= 1u << output.location;
		}
	}
	// mrt_mask holds the exported outputs the draw writes (color output mask applied).
	uint32_t active = 0;
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((state.mrt_mask & exported & (1u << slot)) != 0 &&
		    ctx.GetRenderTarget(slot).Bound()) {
			active |= 1u << slot;
		}
	}
	AliasedColorTargets aliased;
	const auto          reason = PlanAliasedColorTargets(buffer.GetGraphics(), ctx, active, aliased);
	if (!reason.empty()) {
		// No exact shared attachment: each target keeps its own output and blend in its own pass.
		const auto passes = PlanAliasedColorPasses(buffer.GetGraphics(), ctx, active, state.aliased_passes);
		if (!passes.empty()) {
			EXIT("aliased color targets: %s\nper-target passes: %s\n", reason.c_str(),
			     passes.c_str());
		}
		return;
	}
	if (aliased.Active()) {
		state.ps_input_info = {};
		state.mrt_mask      = 0;
		pipeline_cache.GetGraphicsPrograms(buffer, state, single_sample, &aliased);
	}
}

// Merged targets were discovered like any other; check that they resolved to the same image view,
// then keep only the attachment that carries their components.
static void MergeAliasedColorTargets(DrawRenderState& state) {
	const auto& pixel = state.ps_input_info;
	std::array<uint32_t, 8> slots {};
	for (uint32_t index = 0; index < 8u; index++) slots[index] = ShaderPixelExportTarget(pixel.target_shader_mask, index);
	uint32_t kept = 0;
	// Kept colors move down to `kept` (< i once one merged): color_info[i] is read before it moves.
	const auto keep = [&](uint32_t i) {
		if (kept != i) state.color_info[kept] = state.color_info[i];
		kept++;
	};
	for (uint32_t i = 0; i < state.color_count; i++) {
		const auto& color = state.color_info[i];
		const auto  slot  = color.target_slot;
		const auto index = static_cast<uint32_t>(std::find(slots.begin(), slots.end(), slot) - slots.begin());
		if (index >= 8u || pixel.target_merge_mask[index] == 0) {
			keep(i);
			continue;
		}
		const auto destination = slots[pixel.target_merge_slot[index]];
		if (destination == slot) {
			keep(i);
			continue;
		}
		RenderColorInfo* primary = nullptr;
		for (uint32_t j = 0; j < kept; j++) {
			primary =
			    state.color_info[j].target_slot == destination ? &state.color_info[j] : primary;
		}
		const auto& view = color.desc.view_info;
		if (primary == nullptr || primary->image_id != color.image_id ||
		    !(primary->desc.view_info == view) ||
		    primary->desc.info.samples != color.desc.info.samples) {
			EXIT("aliased color targets: slot %u does not resolve to the image view of slot %u\n",
			     slot, destination);
		}
		primary->merged_slots |= 1u << slot;
		static std::atomic_uint log_count = 0;
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 64) {
			LOGF("AliasedColorTargets: merge slot=%u into slot=%u image=%u format=%u type=%u "
			     "mip=%u+%u layer=%u+%u samples=%u components=0x%x/0x%x alpha_source=%u\n",
			     slot, destination, color.image_id.index, static_cast<uint32_t>(view.format),
			     static_cast<uint32_t>(view.type), view.base_level, view.level_count,
			     view.base_layer, view.layer_count, color.desc.info.samples,
			     pixel.target_merge_mask[pixel.target_merge_slot[index]], pixel.target_merge_mask[index],
			     pixel.target_merge_alpha_source ? 1u : 0u);
		}
	}
	state.color_count = kept;
	if (pixel.target_merge_alpha_source && state.color_count != 1) {
		EXIT("aliased color targets: E6 the second blend source needs a single attachment, "
		     "got %u\n",
		     state.color_count);
	}
}

// The pixel shader permutation depends on whether the draw is single-sampled, which is only known
// once its targets are resolved, and resolving them needs the shader outputs. The first lookup
// therefore guesses, and a wrong guess compiles a permutation that is thrown away (in one title,
// hundreds of extra pixel shader compiles per run). Guess what this shader last resolved to, else what
// the previous draw resolved to; the check after target resolution still corrects any miss.
struct SingleSampleGuess {
	std::unordered_map<uint64_t, bool> by_shader;
	bool                               last = true;
};

static SingleSampleGuess& GetSingleSampleGuess() {
	static thread_local SingleSampleGuess guess;
	return guess;
}

static bool GuessSingleSample(uint64_t ps_address) {
	const auto& guess = GetSingleSampleGuess();
	if (const auto it = guess.by_shader.find(ps_address); it != guess.by_shader.end()) {
		return it->second;
	}
	return guess.last;
}

// KYTY_PIPELINE_PARALLEL: the targets that draws resolved, by the registers that select them, so the
// back thread can predict the pipeline keys of queued draws (under the render mutex).
// shortcut: a stale entry only mispredicts (one wasted compilation); cleared past 4096 entries.
static std::unordered_map<uint64_t, RenderColorInfo> g_color_targets;
static std::unordered_map<uint64_t, RenderDepthInfo> g_depth_targets;

static uint64_t ColorTargetKey(const HW::Context& hw, uint32_t slot) {
	const auto&    rt       = hw.GetRenderTarget(slot);
	const uint32_t extra[2] = {slot, render_target_mask_slot(hw.GetRenderTargetMask(), slot)};
	return XXH3_64bits_withSeed(&rt, sizeof(rt), XXH3_64bits(extra, sizeof(extra)));
}

// The registers ResolveRenderDepthTarget decides the attachment from.
static uint64_t DepthTargetKey(const HW::Context& hw) {
	const auto&    z           = hw.GetDepthRenderTarget();
	const auto&    rc          = hw.GetRenderControl();
	const auto&    dc          = hw.GetDepthControl();
	const bool     has_stencil = z.stencil_info.format != Prospero::StencilFormat::kInvalid;
	const uint32_t active[2]   = {
        dc.z_enable || dc.depth_bounds_enable || rc.depth_clear_enable || rc.copy_depth_to_color ? 1u : 0u,
        has_stencil && (dc.stencil_enable || rc.stencil_clear_enable || rc.copy_stencil_to_color) ? 1u : 0u};
	return XXH3_64bits_withSeed(&z, sizeof(z), XXH3_64bits(active, sizeof(active)));
}

template <typename Info>
static void RememberTarget(std::unordered_map<uint64_t, Info>& targets, uint64_t key, const Info& info) {
	if (targets.size() >= 4096) targets.clear();
	targets[key] = info;
}

// The registers target resolution reads (ResolveRenderColorTarget for the mrt_mask slots,
// ResolveRenderDepthTarget), as bytes: equal bytes resolve to equal descriptions.
struct TargetInputs {
	uint32_t                                                   mrt_mask = 0;
	uint32_t                                                   rt_mask  = 0;
	std::array<HW::RenderTarget, RENDER_COLOR_ATTACHMENTS_MAX> rt {};
	HW::DepthRenderTarget                                      z {};
	HW::RenderControl                                          rc {};
	HW::DepthControl                                           dc {};
	HW::StencilControl                                         sc {};
	HW::StencilMask                                            sm {};
	float                                                      depth_clear   = 0.0f;
	uint8_t                                                    stencil_clear = 0;
	// ResolveStencilExport: the depth state also depends on DB_SHADER_CONTROL's stencil exports.
	ShaderStencilExport                                        stencil_export = ShaderStencilExport::None;
};

template <typename T>
static bool SameBytes(const T& kept, const T& current) {
	static_assert(std::is_trivially_copyable_v<T>);
	return std::memcmp(&kept, &current, sizeof(T)) == 0;
}

template <typename T>
static void CopyBytes(T& kept, const T& current) {
	static_assert(std::is_trivially_copyable_v<T>);
	std::memcpy(&kept, &current, sizeof(T));
}

static bool SameTargetInputs(const TargetInputs& in, const HW::Context& hw, uint32_t mrt_mask,
                             ShaderStencilExport stencil_export) {
	if (in.mrt_mask != mrt_mask || in.rt_mask != hw.GetRenderTargetMask() ||
	    in.stencil_export != stencil_export)
		return false;
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((mrt_mask & (1u << slot)) != 0 && !SameBytes(in.rt[slot], hw.GetRenderTarget(slot))) return false;
	}
	const float   depth_clear   = hw.GetDepthClearValue();
	const uint8_t stencil_clear = hw.GetStencilClearValue();
	return SameBytes(in.z, hw.GetDepthRenderTarget()) && SameBytes(in.rc, hw.GetRenderControl()) &&
	       SameBytes(in.dc, hw.GetDepthControl()) && SameBytes(in.sc, hw.GetStencilControl()) &&
	       SameBytes(in.sm, hw.GetStencilMask()) && SameBytes(in.depth_clear, depth_clear) &&
	       in.stencil_clear == stencil_clear;
}

static void CaptureTargetInputs(TargetInputs& in, const HW::Context& hw, uint32_t mrt_mask,
                                ShaderStencilExport stencil_export) {
	in.mrt_mask       = mrt_mask;
	in.stencil_export = stencil_export;
	in.rt_mask  = hw.GetRenderTargetMask();
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((mrt_mask & (1u << slot)) != 0) CopyBytes(in.rt[slot], hw.GetRenderTarget(slot));
	}
	CopyBytes(in.z, hw.GetDepthRenderTarget());
	CopyBytes(in.rc, hw.GetRenderControl());
	CopyBytes(in.dc, hw.GetDepthControl());
	CopyBytes(in.sc, hw.GetStencilControl());
	CopyBytes(in.sm, hw.GetStencilMask());
	CopyBytes(in.depth_clear, hw.GetDepthClearValue());
	in.stencil_clear = hw.GetStencilClearValue();
}

// KYTY_TARGET_REUSE (default 1; 0 turns it off): on the CP back thread, a record whose target registers equal the
// previous record's takes that record's resolution while its searches stay valid (FindImageMemo:
// kept, image epoch unchanged); FindImage's other effects and BindRenderTarget are replayed, except
// a color metadata clear that would do nothing again (TextureCache::KeepColorClear).
// 2: resolve anyway and count records whose resolution differs (PERF tgtback mismatch), whose kept
// clears acted or whose bound targets differ from what the replay binds.
static int TargetReuseMode() noexcept {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_TARGET_REUSE");
		return value != nullptr ? std::atoi(value) : 1;
	}();
	return mode;
}

// The last target resolution of the CP back thread (KYTY_TARGET_REUSE, KYTY_BIND_PROF repeats).
struct PreviousTargets {
	bool         valid = false;
	TargetInputs inputs;
	// The colors as the slot loop left them (before aliased merges), the depth as resolved.
	uint32_t                                                  color_count = 0;
	std::array<RenderColorInfo, RENDER_COLOR_ATTACHMENTS_MAX> colors {};
	RenderDepthInfo                                           depth {};
	// Every search of the record may be kept (FindImageMemo), all at this image epoch.
	bool     kept  = false;
	uint64_t epoch = 0;
	uint32_t meta  = 0; // targets with DCC/CMASK metadata (FindImage materializes their clears)
	std::array<uint64_t, RENDER_COLOR_ATTACHMENTS_MAX + 1> hash {}; // prediction keys, depth last
	// The last color metadata clear result of each color, depth last (KYTY_TARGET_REUSE keeps it).
	std::array<TextureCache::ColorClearResult, RENDER_COLOR_ATTACHMENTS_MAX + 1> clears {};
	// The slot loop wrote colors[color_count] (a slot without image); otherwise it is as constructed.
	bool tail = false;
};

// Two buffers, swapped when a record resolves: the kept targets are not copied per record.
static thread_local std::array<PreviousTargets, 2> t_targets;
static thread_local uint32_t                       t_targets_current = 0;

static uint32_t KeptColorEntries(uint32_t color_count) {
	return std::min(color_count + 1u, RENDER_COLOR_ATTACHMENTS_MAX);
}

static bool SameDesc(const TextureCache::ImageDesc& a, const TextureCache::ImageDesc& b) {
	const auto& x = a.info;
	const auto& y = b.info;
	const auto& m = x.metadata;
	const auto& n = y.metadata;
	return a.type == b.type && a.heap == b.heap && a.view_info == b.view_info && x.data == y.data &&
	       x.stencil == y.stencil && m.range == n.range && m.kind == n.kind && m.clear_word == n.clear_word &&
	       m.compression == n.compression && m.stencil_compressed == n.stencil_compressed &&
	       m.clear_register_valid == n.clear_register_valid && m.dcc_alpha_msb == n.dcc_alpha_msb &&
	       x.htile_initial_clear == y.htile_initial_clear && x.pixel_format == y.pixel_format &&
	       x.guest_format == y.guest_format && x.type == y.type && x.extent == y.extent &&
	       x.resources == y.resources && x.pitch == y.pitch && x.bytes_per_block == y.bytes_per_block &&
	       x.samples == y.samples && x.tile_mode == y.tile_mode && x.bgra16 == y.bgra16 &&
	       x.tiled_slice_stride == y.tiled_slice_stride && x.first_tail_level == y.first_tail_level;
}

static bool SameColor(const RenderColorInfo& a, const RenderColorInfo& b) {
	return a.image_id == b.image_id && a.target_slot == b.target_slot && a.guest_mip_level == b.guest_mip_level &&
	       a.guest_array_layer == b.guest_array_layer && a.export_mapping == b.export_mapping &&
	       a.merged_slots == b.merged_slots && a.pass_slots == b.pass_slots && SameDesc(a.desc, b.desc);
}

static bool SameDepth(const RenderDepthInfo& a, const RenderDepthInfo& b) {
	return a.image_id == b.image_id && SameDesc(a.desc, b.desc) && a.depth_clear_enable == b.depth_clear_enable &&
	       a.load_clear_aspects == b.load_clear_aspects &&
	       SameBytes(a.depth_clear_value, b.depth_clear_value) && a.depth_test_enable == b.depth_test_enable &&
	       a.depth_write_enable == b.depth_write_enable && a.depth_compare_op == b.depth_compare_op &&
	       a.depth_bounds_test_enable == b.depth_bounds_test_enable &&
	       a.stencil_clear_enable == b.stencil_clear_enable && a.stencil_clear_value == b.stencil_clear_value &&
	       a.stencil_test_enable == b.stencil_test_enable && a.stencil_front == b.stencil_front &&
	       a.stencil_back == b.stencil_back;
}

using KeptFinds  = std::array<TextureCache::KeptFind, RENDER_COLOR_ATTACHMENTS_MAX + 1>;
using FindMemos  = std::array<TextureCache::FindImageMemo, RENDER_COLOR_ATTACHMENTS_MAX + 1>;
// Scratch of the back's target resolution, written before read (no per-record construction).
static thread_local KeptFinds  t_kept_finds;
static thread_local FindMemos  t_find_memos;

// The searches of a kept resolution, colors then depth (the order the slot loop binds them).
static uint32_t GetKeptFinds(const PreviousTargets& kept, KeptFinds& finds) {
	uint32_t count = 0;
	for (uint32_t i = 0; i < kept.color_count; i++) {
		const auto& color = kept.colors[i];
		finds[count++]    = {color.image_id, &color.desc, color.guest_array_layer, &kept.clears[i]};
	}
	if (kept.depth.image_id) {
		finds[count++] = {kept.depth.image_id, &kept.depth.desc, 0, &kept.clears[RENDER_COLOR_ATTACHMENTS_MAX]};
	}
	return count;
}

// KYTY_TARGET_REUSE=2: which part of a resolution differs from the kept one ("" when none).
static const char* TargetMismatch(const PreviousTargets& kept, const PreviousTargets& resolved) {
	if (kept.color_count != resolved.color_count) return "color_count";
	for (uint32_t i = 0; i < KeptColorEntries(kept.color_count); i++) {
		if (!SameColor(kept.colors[i], resolved.colors[i])) return i < kept.color_count ? "color" : "color_tail";
	}
	return SameDepth(kept.depth, resolved.depth) ? "" : "depth";
}

// One target of a resolution: whether its search may be kept, at which epoch.
static void NoteTargetFind(PreviousTargets& next, const TextureCache::ImageDesc& desc, ImageId id,
                           const TextureCache::FindImageMemo& memo, bool prof) {
	if (!id) {
		// Nothing bound: no search (decided by the registers alone), or a heap wait (not kept).
		if (desc.info.data.address != 0) next.kept = false;
		return;
	}
	if (prof) PerfStats::Add(PerfStats::Counter::TgtFindCount, 1);
	if (desc.info.metadata.kind == ImageMetadataKind::Dcc || desc.info.metadata.kind == ImageMetadataKind::Cmask) {
		next.meta++;
	}
	if (memo.id != id || (next.epoch != 0 && memo.epoch != next.epoch)) {
		next.kept = false;
		return;
	}
	next.epoch = memo.epoch;
	if (prof) PerfStats::Add(PerfStats::Counter::TgtFindKept, 1);
}

// The targets of a queued draw from the remembered ones; false when one is unknown or the draw would
// take another path (aliased targets, mixed sample counts, nothing to draw, another pixel permutation).
static bool PredictTargets(const CpPipeline::DrawRecord& record, DrawRenderState& state) {
	const auto& hw = record.registers;
	if (std::ranges::any_of(state.ps_input_info.target_merge_mask, [](auto mask) { return mask != 0; })) {
		return false;
	}
	state.color_count = 0;
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		if ((state.mrt_mask & (1u << slot)) == 0) continue;
		const auto found = g_color_targets.find(ColorTargetKey(hw, slot));
		if (found == g_color_targets.end()) return false;
		if (found->second.image_id) state.color_info[state.color_count++] = found->second;
	}
	const auto depth = g_depth_targets.find(DepthTargetKey(hw));
	if (depth == g_depth_targets.end() || depth->second.left_out) return false;
	state.depth_info = depth->second;
	const auto colors       = std::span {state.color_info, state.color_count};
	const auto pass_samples = state.depth_info.image_id ? state.depth_info.desc.info.samples
	                                                    : state.color_info[0].desc.info.samples;
	if (std::ranges::any_of(colors, [&](const RenderColorInfo& color) {
		    return color.desc.info.samples != pass_samples;
	    })) {
		return false;
	}
	if (state.color_count == 0 && !state.depth_info.image_id && !state.ps_active) return false;
	return !state.ps_active || state.ps_input_info.ps_single_sample ==
	                               DrawUsesSingleSample(colors, state.depth_info, hw.GetAaConfig());
}

static void CheckResolvedDrawState(const DrawRenderState& state);

// KYTY_PERF_STATS ("PERF cpindirect"), GPU thread: the class PipelineDraw gave the draw it left to the
// GPU thread for its arguments, and the program lookup time of its body (RunArgsFallback).
static thread_local CpPipeline::ArgsClass t_args_class     = CpPipeline::ArgsClass::Count;
static thread_local bool                  t_args_timing    = false;
static thread_local uint64_t              t_args_lookup_ns = 0;

bool RenderExecutor::PrepareDrawRenderState(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                        DrawRenderState& state, CpPipeline::DrawRecord* record,
                                            DrawPrepared prepared) {
	if (prepared != DrawPrepared::LookedUpHeapBegun) {
		m_context.GetImageHeap().BeginDraw();
	}
	const auto ps_address = buffer.GetShaders().GetPs().ps_regs.data_addr;
	if (prepared == DrawPrepared::No) {
		CpSplitProf::LookupScope lookup;
		const auto t0 = t_args_timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
		RefreshShaders(buffer, state, GuessSingleSample(ps_address), true);
		if (t_args_timing) {
			t_args_lookup_ns += static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		}
	}
	// Vertex programs the host cannot run are not compiled.
	if (!state.vertex_info[0].stage) {
		return false;
	}
	// An empty screen scissor rasterizes nothing in any viewport, so only vertex-stage buffer
	// writes would remain (a mip reduction can end with a 0x0 pass past the last level).
	const auto& vp = buffer.GetRegisters().GetScreenViewport();
	if ((vp.screen_scissor_right <= vp.screen_scissor_left ||
	     vp.screen_scissor_bottom <= vp.screen_scissor_top) &&
	    std::ranges::none_of(state.VertexStages(), HasShaderBufferWrites,
	                         &ShaderVertexInputInfo::stage)) {
		return false;
	}
	const bool remember = m_context.GetPipelineCache().ParallelEnabled() && CpPipeline::Mode() != 0;
	{ // KYTY_BIND_PROF: target resolution
		using Clock = std::chrono::steady_clock;
		const bool  prof  = PerfStats::BackProfEnabled();
		const auto& hw    = buffer.GetRegisters();
		auto&       cache = m_context.GetTextureCache();
		const int reuse_mode = CpPipeline::IsBackThread() ? TargetReuseMode() : 0;
		// Repeats are taken for records that start with no target (all do today).
		const bool track = (prof || reuse_mode != 0) && state.color_count == 0 && !state.depth_info.image_id;
		auto&      previous = t_targets[t_targets_current];
		auto&      next     = t_targets[t_targets_current ^ 1u];
		if (track) {
			next.valid = true;
			next.kept  = true;
			next.epoch = 0;
			next.meta  = 0;
			next.hash  = {};
			next.tail  = false;
		}
		if (track && prof) { // the prediction keys (registers hashed), outside the resolve bucket
			PerfStats::ScopedTimer hash_timer(PerfStats::Counter::TgtHashNs, true);
			for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
				if ((state.mrt_mask & (1u << slot)) != 0) next.hash[slot] = ColorTargetKey(hw, slot);
			}
			next.hash[RENDER_COLOR_ATTACHMENTS_MAX] = DepthTargetKey(hw);
		}
		const auto start    = prof ? Clock::now() : Clock::time_point {};
		bool       same     = false;
		bool       reusable = false;
		// KYTY_BIND_PROF with KYTY_TARGET_REUSE=1: the reuse path in chained timestamps (PERF tgtreuse).
		const bool                       split = prof && reuse_mode == 1;
		std::array<Clock::time_point, 8> mark {};
		if (track) {
			PerfStats::ScopedTimer key_timer(PerfStats::Counter::TgtKeyNs, prof);
			if (split) mark[0] = Clock::now();
			same = previous.valid &&
			       SameTargetInputs(previous.inputs, hw, state.mrt_mask,
			                        ResolveStencilExport(hw, buffer.GetGraphics().stencil_export_enabled));
			if (split) mark[1] = Clock::now();
			// Mode 1: the replay checks the epoch under its own lock.
			reusable = same && previous.kept && (reuse_mode == 1 || previous.epoch == cache.ImageIndexEpoch());
			if (split) mark[2] = Clock::now();
		}
		bool     reused       = false;
		uint32_t reused_finds = 0; // KYTY_BIND_PROF: the reused record's counts are added after its timed span
		if (reusable && reuse_mode == 1) {
			auto&          finds = t_kept_finds;
			const uint32_t count = GetKeptFinds(previous, finds);
			uint32_t       keep  = 0;
			reused = cache.ReplayKeptFinds(std::span {finds.data(), count}, previous.epoch, keep);
			if (split) mark[3] = Clock::now();
			if (reused) {
				// A clear that would do nothing again (same metadata, check still stored and valid) is kept.
				// The result is updated in place: finds[i].clear points to it.
				for (uint32_t i = 0; i < count; i++) {
					cache.ReplayColorClear(finds[i], (keep >> i & 1u) != 0,
					                       previous.clears[i < previous.color_count ? i : RENDER_COLOR_ATTACHMENTS_MAX]);
				}
				if (split) mark[4] = Clock::now();
				// shortcut: RememberTarget is skipped; equal registers already map to these targets unless
				// an inline draw cleared the map meanwhile (one misprediction). Upgrade if mispredictions rise.
				for (uint32_t i = 0; i < count; i++) BindRenderTarget(finds[i].id);
				if (split) mark[5] = Clock::now();
				// The draw state starts as constructed (DrawRecord reset): only written entries are copied.
				std::copy_n(previous.colors.begin(),
				            previous.tail ? KeptColorEntries(previous.color_count) : previous.color_count,
				            state.color_info);
				state.color_count = previous.color_count;
				state.depth_info  = previous.depth;
				if (split) {
					mark[6] = Clock::now();
					mark[7] = Clock::now();
				}
				reused_finds = count;
			}
			if (prof && !reused) PerfStats::Add(PerfStats::Counter::TgtReplayRefused, 1);
		}
		// =2: what the replay would keep and bind, checked against the resolution below.
		auto&      verify_finds = t_kept_finds;
		uint32_t   verify_count = 0;
		uint32_t   verify_keep  = 0;
		const auto bound_before = m_bound_images.size();
		if (reusable && reuse_mode == 2) {
			verify_count = GetKeptFinds(previous, verify_finds);
			verify_keep  = cache.KeptColorClears(std::span {verify_finds.data(), verify_count});
		}
		auto& memos = t_find_memos;
		if (track && !reused) memos.fill({});
		PerfStats::t_target_prof = prof;
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX && !reused; slot++) {
			if ((state.mrt_mask & (1u << slot)) != 0) {
				auto& color = state.color_info[state.color_count];
				ResolveRenderColorTarget(buffer, color, slot, false, false, track ? &memos[slot] : nullptr);
				if (track) NoteTargetFind(next, color.desc, color.image_id, memos[slot], prof);
				if (track && !color.image_id) next.tail = true;
				if (remember) {
					PerfStats::ScopedTimer remember_timer(PerfStats::Counter::TgtRememberNs, prof);
					RememberTarget(g_color_targets, ColorTargetKey(hw, slot), color);
				}
				if (color.image_id) {
					if (track) next.clears[state.color_count] = memos[slot].clear;
					state.color_count++;
				}
			}
		}
		if (track && !reused) {
			next.color_count = state.color_count;
			std::copy_n(state.color_info, KeptColorEntries(state.color_count), next.colors.begin());
		}
		const auto merge_start = prof ? Clock::now() : Clock::time_point {};
		MergeAliasedColorTargets(state);
		if (state.aliased_passes != 0) {
			uint32_t resolved = 0;
			for (uint32_t i = 0; i < state.color_count; i++) {
				resolved |= 1u << state.color_info[i].target_slot;
				state.color_info[i].pass_slots = state.aliased_passes;
			}
			if (resolved != state.aliased_passes) {
				EXIT("aliased color targets: per-target passes resolved slots 0x%x of group 0x%x\n",
				     resolved, state.aliased_passes);
			}
		}
		uint64_t merge_ns = 0;
		if (prof) {
			merge_ns = static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - merge_start).count());
			if (!reused) PerfStats::Add(PerfStats::Counter::TgtMergeNs, merge_ns);
		}
		if (!reused) {
			ResolveRenderDepthTarget(buffer, state.depth_info,
			                         track ? &memos[RENDER_COLOR_ATTACHMENTS_MAX] : nullptr);
		}
		PerfStats::t_target_prof = false;
		if (track && !reused) {
			NoteTargetFind(next, state.depth_info.desc, state.depth_info.image_id,
			               memos[RENDER_COLOR_ATTACHMENTS_MAX], prof);
			next.depth                                = state.depth_info;
			next.clears[RENDER_COLOR_ATTACHMENTS_MAX] = memos[RENDER_COLOR_ATTACHMENTS_MAX].clear;
		}
		if (reusable && reuse_mode == 2) {
			const char* mismatch = TargetMismatch(previous, next);
			if (mismatch[0] == '\0') {
				// A kept clear must be one the resolution did nothing in, along the same return.
				for (uint32_t i = 0; i < verify_count && mismatch[0] == '\0'; i++) {
					if ((verify_keep >> i & 1u) == 0) continue;
					if (prof) PerfStats::Add(PerfStats::Counter::TgtVerifiedKeeps, 1);
					const auto& real = next.clears[i < next.color_count ? i : RENDER_COLOR_ATTACHMENTS_MAX];
					auto        path = verify_finds[i].clear->path;
					if (path == TextureCache::ColorClearResult::Checked) path = TextureCache::ColorClearResult::SameCheck;
					if (real.Acted() || real.path != path) mismatch = "clear_kept";
				}
				// The replay binds the kept images in the order the resolution did.
				const bool same_binds = m_bound_images.size() - bound_before == verify_count &&
				                        std::equal(verify_finds.begin(), verify_finds.begin() + verify_count,
				                                   m_bound_images.begin() + static_cast<ptrdiff_t>(bound_before),
				                                   [](const auto& find, ImageId id) { return find.id == id; });
				if (mismatch[0] == '\0' && !same_binds) mismatch = "bind";
			}
			if (prof) {
				PerfStats::Add(PerfStats::Counter::TgtVerified, 1);
				if (mismatch[0] != '\0') PerfStats::Add(PerfStats::Counter::TgtMismatch, 1);
			}
			static std::atomic_uint logged = 0;
			if (mismatch[0] != '\0' && logged.fetch_add(1, std::memory_order_relaxed) < 16) {
				std::printf("KYTY_TARGET_REUSE=2: %s differs (mrt=0x%x colors=%u/%u depth=%u/%u)\n", mismatch,
				            state.mrt_mask, previous.color_count, next.color_count,
				            static_cast<uint32_t>(previous.depth.image_id.index),
				            static_cast<uint32_t>(next.depth.image_id.index));
			}
		}
		if (remember && !reused) {
			PerfStats::ScopedTimer remember_timer(PerfStats::Counter::TgtRememberNs, prof);
			RememberTarget(g_depth_targets, DepthTargetKey(hw), state.depth_info);
		}
		if (track && !reused) {
			PerfStats::ScopedTimer key_timer(PerfStats::Counter::TgtKeyNs, prof);
			CaptureTargetInputs(next.inputs, hw, state.mrt_mask,
			                    ResolveStencilExport(hw, buffer.GetGraphics().stencil_export_enabled));
		}
		if (prof) {
			const auto ns = static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
			PerfStats::Add(PerfStats::Counter::BackResolveNs, ns);
			PerfStats::Add(PerfStats::Counter::TgtRecords, 1);
			if (reused) { // outside the span: only clock reads stay inside it (and the key timer's add)
				using C = PerfStats::Counter;
				PerfStats::Add(C::TgtMergeNs, merge_ns);
				PerfStats::Add(C::TgtReuseMergeNs, merge_ns);
				if (split) {
					constexpr std::array<C, 7> buckets {C::TgtReuseCmpNs,  C::TgtReuseEpochNs, C::TgtReuseLockNs,
					                                    C::TgtReuseClearNs, C::TgtReuseBindNs, C::TgtReuseCopyNs,
					                                    C::TgtReuseEmptyNs};
					for (uint32_t i = 0; i < buckets.size(); i++) {
						PerfStats::Add(buckets[i], static_cast<uint64_t>(
						                               std::chrono::duration_cast<std::chrono::nanoseconds>(
						                                   mark[i + 1] - mark[i])
						                                   .count()));
					}
				}
				PerfStats::Add(C::TgtReused, 1);
				PerfStats::Add(C::TgtReuseTargets, reused_finds);
				for (uint32_t i = 0; i < reused_finds; i++) {
					const auto& r = previous.clears[i < previous.color_count ? i : RENDER_COLOR_ATTACHMENTS_MAX];
					PerfStats::Add(static_cast<C>(static_cast<uint32_t>(C::TgtClearNoMeta) + r.path), 1);
					if (r.meta_changed) PerfStats::Add(C::TgtClearMetaChanged, 1);
					if (r.erased) PerfStats::Add(C::TgtClearErased, 1);
					if (r.cleared) PerfStats::Add(C::TgtClearCleared, 1);
					if (r.Acted()) PerfStats::Add(C::TgtClearActed, 1);
					if (r.kept) PerfStats::Add(C::TgtClearKept, 1);
				}
			}
			if (track && previous.valid && previous.inputs.mrt_mask == state.mrt_mask && previous.hash == next.hash) {
				PerfStats::Add(PerfStats::Counter::TgtSameHash, 1);
				PerfStats::Add(PerfStats::Counter::TgtSameHashNs, ns);
			}
			if (same) {
				PerfStats::Add(PerfStats::Counter::TgtSameExact, 1);
				PerfStats::Add(PerfStats::Counter::TgtSameExactNs, ns);
				if (!previous.kept) {
					PerfStats::Add(PerfStats::Counter::TgtUnkept, 1);
				} else if (!reusable) {
					PerfStats::Add(PerfStats::Counter::TgtEpochMoved, 1);
				} else {
					PerfStats::Add(PerfStats::Counter::TgtReusable, 1);
					PerfStats::Add(PerfStats::Counter::TgtReusableNs, ns);
					PerfStats::Add(PerfStats::Counter::TgtReusableMeta, previous.meta);
				}
			}
		}
		if (!track) {
			previous.valid = false;
		} else if (!reused) {
			t_targets_current ^= 1u;
		}
	}
	if (prepared != DrawPrepared::No && DrawStateInPlaceMode() == 2) {
		CheckResolvedDrawState(state);
	}
	if (state.depth_info.left_out) {
		return false;
	}
	// TODO(PPSA09243): Vulkan passes take one sample count. Where PS5 attachments mix counts,
	// keep those matching the raster count instead of resolving multisampled shadows.
	const auto colors       = std::span {state.color_info, state.color_count};
	const auto pass_samples = state.depth_info.image_id ? state.depth_info.desc.info.samples
	                                                    : state.color_info[0].desc.info.samples;
	if (std::ranges::any_of(colors, [&](const RenderColorInfo& color) {
		    return color.desc.info.samples != pass_samples;
	    })) {
		const auto raster =
		    render_sample_count(buffer.GetRegisters().GetAaConfig().msaa_num_samples);
		// Every target was bound as an attachment; a dropped one must not stay marked, or a stage
		// sampling it looks for an attachment layout this pass never sets.
		std::array<ImageId, RENDER_COLOR_ATTACHMENTS_MAX + 1> unmarked {};
		size_t                                                unmarked_count = 0;
		for (const auto& color: colors) {
			if (color.desc.info.samples != raster) unmarked[unmarked_count++] = color.image_id;
		}
		const auto dropped = std::ranges::remove_if(colors, [&](const RenderColorInfo& color) {
			return color.desc.info.samples != raster;
		});
		state.color_count -= static_cast<uint32_t>(dropped.size());
		if (state.depth_info.image_id && state.depth_info.desc.info.samples != raster) {
			unmarked[unmarked_count++] = state.depth_info.image_id;
			state.depth_info           = {};
		}
		const auto kept = std::span {state.color_info, state.color_count};
		for (size_t i = 0; i < unmarked_count; i++) {
			const auto id = unmarked[i];
			if (state.depth_info.image_id == id ||
			    std::ranges::any_of(kept, [&](const RenderColorInfo& c) { return c.image_id == id; })) {
				continue;
			}
			m_context.GetTextureCache().GetImage(id).binding.is_target = false;
		}
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Warning: dropping attachments whose sample count differs from the raster.\n");
		}
	}

	if (state.color_count == 0 && !state.depth_info.image_id && !state.ps_active) {
		LogFramebufferSkip(draw.Name(), state.color_info[0], state.depth_info, buffer,
		                   draw.index_count, 0);
		return false;
	}

	// Shader outputs identify active attachments; finalize centroid after resolving them.
	const bool single_sample = DrawUsesSingleSample(std::span {state.color_info, state.color_count},
	                                                state.depth_info,
	                                                buffer.GetRegisters().GetAaConfig());
	if (state.ps_active) {
		if (record != nullptr) {
			// The GPU thread owns the guess; it applies this once the record is done.
			record->feedback_valid         = true;
			record->feedback_ps_address    = ps_address;
			record->feedback_single_sample = single_sample;
		} else {
			auto& guess                 = GetSingleSampleGuess();
			guess.last                  = single_sample;
			guess.by_shader[ps_address] = single_sample;
		}
		if (state.ps_input_info.ps_single_sample != single_sample) {
			if (record != nullptr) {
				// Program lookups stay on the GPU thread, which may need this mutex meanwhile.
				record->relookup_single_sample = single_sample;
				const bool back                = CpPipeline::IsBackThread();
				if (back) m_context.GetMutex().Unlock();
				CpPipeline::RequestRelookup(*record);
				if (back) m_context.GetMutex().Lock();
			} else {
				CpSplitProf::LookupScope lookup;
				RefreshShaders(buffer, state, single_sample);
			}
		}
	}

	return true;
}

static PreparedIndexBuffer PrepareIndexBuffer(CommandBuffer&               buffer,
                                              const DrawIndexBufferSource& source) {
	PreparedIndexBuffer prepared;
	if (source.size == 0) {
		return prepared;
	}
	prepared.type =
	    source.guest_element_size == 4 || source.host_indices32 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
	if (source.host_data != nullptr) {
		auto& stream = buffer.GetContext().GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		prepared.offset = stream.Copy(source.host_data, source.size, 16);
		prepared.buffer = stream.Handle();
	} else {
		const LateRead::Scope late_read(LateRead::Site::Index);
		auto [buffer_ptr, offset] =
		    buffer.GetContext().GetBufferCache().ObtainBuffer(source.address, source.size, false);
		prepared.buffer = buffer_ptr->Handle();
		prepared.offset = offset;
	}
	return prepared;
}

static void CommitVertexBuffers(vk::CommandBuffer            vk_buffer,
                                const PreparedVertexBuffers& prepared) {
	if (prepared.count != 0) {
		// Guest descriptor bounds must survive allocation merging in the cache.
		vk_buffer.bindVertexBuffers2(0, prepared.count, prepared.buffers.data(),
		                             prepared.offsets.data(), prepared.sizes.data(), nullptr);
	}
}

static void CommitIndexBuffer(vk::CommandBuffer vk_buffer, const PreparedIndexBuffer& prepared) {
	if (prepared.buffer == nullptr) {
		return;
	}
	vk_buffer.bindIndexBuffer(prepared.buffer, prepared.offset, prepared.type);
}

// One rendering per window of `layer_window` layers, each on its own views of the attachments.
static std::vector<RenderState> SplitLayers(TextureCache& cache, std::span<const RenderColorInfo> colors,
                                            const RenderDepthInfo& depth, const RenderState& rendering,
                                            uint32_t layer_window) {
	std::vector<RenderState> windows;
	windows.reserve((rendering.num_layers + layer_window - 1) / layer_window);
	for (uint32_t base = 0; base < rendering.num_layers; base += layer_window) {
		auto& window      = windows.emplace_back(rendering);
		window.num_layers = std::min(layer_window, rendering.num_layers - base);
		const auto find_view = [&](ImageId id, ImageViewInfo view) {
			view.base_layer += base;
			view.layer_count = window.num_layers;
			return cache.GetImage(id).FindView(view);
		};
		for (const auto& color: colors) {
			window.color_attachments[color.target_slot].image_view =
			    find_view(color.image_id, color.desc.view_info);
		}
		if (depth.image_id) {
			window.depth_stencil_attachment.image_view = find_view(depth.image_id, depth.desc.view_info);
		}
	}
	return windows;
}

static void LogDrawStateIfNeeded(const CommandBuffer& buffer, const DrawCallInfo& draw,
	                             const DrawRenderState& state, uint32_t index_type_and_size,
                                 const void* index_addr) {
	if (!graphics_debug_dump_enabled()) {
		return;
	}

	if (!draw.indexed && !Prospero::IsRectList(buffer.GetUserConfig().GetPrimType())) {
		return;
	}

	if (state.ps_active) {
		LogDrawTargetState(draw.Name(), state.color_info[0], state.depth_info, buffer,
		                   state.ps_input_info, draw.index_count, 0);
	}
	LogDrawInputState(buffer, state.color_info[0], state.vertex_info[0], index_type_and_size,
	                  draw.index_count, index_addr);
}

static void EmitDrawPrimitives(const HW::UserConfig& ucfg, vk::CommandBuffer vk_buffer,
                               const DrawCallInfo& draw, const DrawEmitInfo& emit) {
	switch (ucfg.GetPrimType()) {
		case Prospero::PrimitiveType::kPointList:
		case Prospero::PrimitiveType::kLineList:
		case Prospero::PrimitiveType::kLineStrip:
		case Prospero::PrimitiveType::kTriList:
		case Prospero::PrimitiveType::kTriFan:
		case Prospero::PrimitiveType::kTriStrip:
		case Prospero::PrimitiveType::kRectList:
		case Prospero::PrimitiveType::kPolygon:
		case Prospero::PrimitiveType::kRectListLegacy:
		case Prospero::PrimitiveType::kPatch:
			if (draw.indexed) {
				vk_buffer.drawIndexed(draw.index_count, draw.instance_count, 0, emit.vertex_offset,
				                      emit.first_instance);
			} else {
				vk_buffer.draw(draw.index_count, draw.instance_count,
				               static_cast<uint32_t>(emit.vertex_offset), emit.first_instance);
			}
			break;
		case Prospero::PrimitiveType::kQuadListLegacy:
			for (uint32_t i = 0; i < (draw.index_count & ~0x3u); i += 4) {
				if (draw.indexed) {
					vk_buffer.drawIndexed(4, draw.instance_count, i, emit.vertex_offset,
					                      emit.first_instance);
				} else {
					vk_buffer.draw(4, draw.instance_count,
					               i + static_cast<uint32_t>(emit.vertex_offset),
					               emit.first_instance);
				}
			}
			break;
		default: EXIT("unknown primitive type: %u\n", static_cast<uint32_t>(ucfg.GetPrimType()));
	}
}

bool RenderExecutor::CopyDepthToColor(CommandBuffer& buffer, const DrawCallInfo& draw,
                                       const DrawEmitInfo& emit, DrawRenderState& state) {
	if (!buffer.GetRegisters().GetRenderControl().copy_depth_to_color) {
		return false;
	}
	auto& ucfg = buffer.GetUserConfig();
	const auto& hw = buffer.GetRegisters();
	auto& depth = state.depth_info;
	auto& color = state.color_info[0];
	EXIT_NOT_IMPLEMENTED(
	    !Prospero::IsRectList(ucfg.GetPrimType()) || draw.indexed || draw.index_count != 3 ||
	    draw.instance_count != 1 || emit.vertex_offset != 0 || emit.first_instance != 0 ||
	    state.color_count != 1 || color.target_slot != 0 || !depth.image_id ||
	    color.desc.info.samples != 1 || depth.desc.info.extent.width != color.Extent().width ||
	    depth.desc.info.extent.height != color.Extent().height ||
	    depth.desc.view_info.layer_count != 1 || color.desc.view_info.layer_count != 1 ||
	    hw.GetBlendControl(0).enable || state.ps_input_info.ps_pixel_kill_enable ||
	    state.ps_input_info.ps_depth_export_enable ||
	    state.ps_input_info.ps_sample_mask_export_enable ||
	    state.ps_input_info.ps_stencil_export != ShaderStencilExport::None);
	// In place: the guest converts its depth buffer into a color view of the same memory. Finding
	// the color image replaces the depth image with a copy of its data, which is the whole copy.
	if (color.desc.info.data.address == depth.desc.info.data.address) {
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			std::printf("depth-to-color copy in place: the color image takes over the depth data\n");
		}
		auto& cache                     = m_context.GetTextureCache();
		color.desc.view_info.base_level = color.guest_mip_level;
		color.desc.view_info.base_layer = color.guest_array_layer;
		color.image_id                  = cache.FindImage(color.desc);
		return true;
	}
	vk::ImageAspectFlags feedback;
	const auto rendering = AcquireRenderTargets(buffer, &color, 1, depth, feedback);
	if (depth.load_clear_aspects) {
		buffer.BeginRendering(rendering);
	}
	auto& cache = m_context.GetTextureCache();
	auto& source = cache.GetImage(depth.image_id);
	auto& destination = cache.GetImage(color.image_id);
	EXIT_NOT_IMPLEMENTED((source.backing.format != vk::Format::eD32Sfloat &&
	                      source.backing.format != vk::Format::eD32SfloatS8Uint) ||
	                     destination.backing.format != vk::Format::eR32Sfloat);
	const auto rect = calc_final_scissor(hw.GetScreenViewport(), hw.GetScanModeControl(),
	                                    {rendering.width, rendering.height}, 0);
	if (rect.right > rect.left && rect.bottom > rect.top &&
	    !m_context.GetGraphics().maintenance8_enabled) {
		// A depth-to-color vkCmdCopyImage needs maintenance8: without it, only a full single-level
		// surface is copied, through a buffer (the bits are kept, no conversion).
		EXIT_NOT_IMPLEMENTED(rect.left != 0 || rect.top != 0 ||
		                     rect.right != static_cast<int>(source.backing.extent.width) ||
		                     rect.bottom != static_cast<int>(source.backing.extent.height) ||
		                     source.backing.extent != destination.backing.extent ||
		                     source.backing.mip_levels != 1 || destination.backing.mip_levels != 1 ||
		                     source.backing.layers != 1 || destination.backing.layers != 1 ||
		                     depth.desc.view_info.base_level != 0 || depth.desc.view_info.base_layer != 0 ||
		                     color.desc.view_info.base_level != 0 || color.desc.view_info.base_layer != 0);
		buffer.EndRendering();
		cache.CopyImageThroughBuffer(color.image_id, depth.image_id);
	} else if (rect.right > rect.left && rect.bottom > rect.top) {
		const vk::ImageCopy region {
		    {vk::ImageAspectFlagBits::eDepth, depth.desc.view_info.base_level,
		     depth.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {vk::ImageAspectFlagBits::eColor, color.desc.view_info.base_level,
		     color.desc.view_info.base_layer, 1}, {rect.left, rect.top, 0},
		    {static_cast<uint32_t>(rect.right - rect.left),
		     static_cast<uint32_t>(rect.bottom - rect.top), 1}};
		buffer.EndRendering();
		const auto command = buffer.Handle();
		source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead,
		               {}, command);
		destination.Transit(vk::ImageLayout::eTransferDstOptimal,
		                    vk::AccessFlagBits2::eTransferWrite, {}, command);
		command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal,
		                  destination.backing.image, vk::ImageLayout::eTransferDstOptimal,
		                  1, &region);
	}
	return true;
}

static void AttachmentPassBarrier(vk::CommandBuffer vk_buffer) {
	vk::MemoryBarrier2 barrier {};
	barrier.srcStageMask  = vk::PipelineStageFlagBits2::eColorAttachmentOutput |
	                        vk::PipelineStageFlagBits2::eEarlyFragmentTests |
	                        vk::PipelineStageFlagBits2::eLateFragmentTests;
	barrier.srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite |
	                        vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
	// A feedback draw also samples its attachments.
	barrier.dstStageMask  = vk::PipelineStageFlagBits2::eAllGraphics;
	barrier.dstAccessMask = barrier.srcAccessMask | vk::AccessFlagBits2::eColorAttachmentRead |
	                        vk::AccessFlagBits2::eDepthStencilAttachmentRead |
	                        vk::AccessFlagBits2::eShaderRead;
	vk::DependencyInfo dependency {};
	dependency.memoryBarrierCount = 1;
	dependency.pMemoryBarriers    = &barrier;
	vk_buffer.pipelineBarrier2(dependency);
}

// KYTY_ASYNC_PIPELINE: buffer, image or by-address writes, whose effects outlive this frame's colors.
static bool DrawWritesAnything(const DrawRenderState& state) {
	return std::ranges::any_of(state.VertexStages(), [](const auto& vs) { return StageWritesAnything(vs.stage); }) ||
	       (state.ps_active && StageWritesAnything(state.ps_input_info.stage));
}

// KYTY_ASYNC_PIPELINE: calls `visit(key, desc, level, layer)` for each color target and the depth
// target when the draw writes it; `key` packs the guest address (40 bits), level, layer and guest
// format: targets of different formats aliasing one address (transient pools) are apart.
template <class Visit>
static void ForEachAsyncTarget(const DrawRenderState& state, Visit visit) {
	auto key = [](const TextureCache::ImageDesc& desc, uint32_t level, uint32_t layer) {
		return (desc.info.data.address & ((uint64_t {1} << 40) - 1)) | (uint64_t {level & 0xfu} << 40) |
		       (uint64_t {layer & 0xfffu} << 44) |
		       (uint64_t {static_cast<uint32_t>(desc.info.guest_format) & 0xffu} << 56);
	};
	for (uint32_t i = 0; i < state.color_count; i++) {
		const auto& color = state.color_info[i];
		visit(key(color.desc, color.guest_mip_level, color.guest_array_layer), color.desc, color.guest_mip_level,
		      color.guest_array_layer);
	}
	const auto& depth = state.depth_info;
	if (depth.image_id && depth.AttachmentWriteAspects()) {
		const auto& view = depth.desc.view_info;
		visit(key(depth.desc, view.base_level, view.base_layer), depth.desc, view.base_level, view.base_layer);
	}
}

// KYTY_ASYNC_REDRAWN_ONLY=0: a draw into any target may be skipped (the rule before it), untracked.
static bool AsyncAnyTarget() {
	static const bool any_target = [] {
		const char* value = std::getenv("KYTY_ASYNC_REDRAWN_ONLY");
		return value != nullptr && std::strcmp(value, "0") == 0;
	}();
	return any_target;
}

bool RenderExecutor::AsyncTargetsDrawnBefore(const DrawRenderState& state, uint64_t frame) {
	if (AsyncAnyTarget()) return true;
	bool drawn = true;
	ForEachAsyncTarget(state, [&](uint64_t key, const auto&, uint32_t, uint32_t) {
		const auto found = m_async_targets.find(key);
		drawn = drawn && found != m_async_targets.end() && AsyncTargetDrawnBefore(found->second, frame);
	});
	return drawn;
}

// KYTY_ASYNC_GEOMETRY_PASS (default on, "0": such a draw waits, as any draw into a new target). Idea of
// skipping multi-target depth-tested passes from their first frame: usa-ratt (a5a933c6, GPL-2.0).
bool RenderExecutor::AsyncGeometryPass(const DrawRenderState& state, uint64_t frame) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_ASYNC_GEOMETRY_PASS");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	const auto& depth = state.depth_info;
	if (!enabled || !depth.image_id) return false;
	uint32_t targets       = 0;
	uint32_t colors_before = 0;
	uint32_t smallest_side = UINT32_MAX;
	bool     depth_before  = false;
	ForEachAsyncTarget(state, [&](uint64_t key, const TextureCache::ImageDesc& desc, uint32_t level, uint32_t) {
		const auto found  = m_async_targets.find(key);
		const bool before = found != m_async_targets.end() && AsyncTargetDrawnBefore(found->second, frame);
		if (targets++ < state.color_count) {
			colors_before += before ? 1u : 0u;
		} else {
			depth_before = before;
		}
		smallest_side = std::min({smallest_side, desc.info.extent.width >> level, desc.info.extent.height >> level});
	});
	return AsyncGeometryPassRuns(state.color_count, colors_before, depth_before, smallest_side,
	                             depth.depth_test_enable && depth.depth_write_enable &&
	                                 depth.depth_compare_op != vk::CompareOp::eAlways);
}

// KYTY_ASYNC_PIPELINE: only a draw whose effects are this frame's colors may be skipped while its pipeline is
// created; any other miss waits, counted by reason.
// KYTY_ASYNC_TESS: a depth-only tessellation draw is skipped too (its creation froze the draw thread); later
// passes then miss its depth for the frames it waits.
PerfStats::Counter RenderExecutor::AsyncBlockReason(const DrawRenderState& state, bool passes) {
	using PerfStats::Counter;
	const auto& pipeline_cache = m_context.GetPipelineCache();
	const bool  tess_skip      = pipeline_cache.AsyncTess() && state.VertexStages().size() == 3;
	const auto  frame          = pipeline_cache.Frame();
	return passes                                       ? Counter::AsyncBlockPasses
	       : DrawWritesAnything(state)                  ? Counter::AsyncBlockWrites
	       : state.color_count == 0 && !tess_skip       ? Counter::AsyncBlockDepthOnly
	       : m_context.GetOcclusionQueries().Counting() ? Counter::AsyncBlockQuery
	       : !AsyncTargetsDrawnBefore(state, frame) && !AsyncGeometryPass(state, frame)
	           ? Counter::AsyncBlockNotRedrawn
	           : Counter::Count;
}

bool RenderExecutor::NoteAsyncTargetsDrawn(const DrawRenderState& state, uint64_t frame) {
	if (AsyncAnyTarget()) return false;
	bool skipped = false;
	// shortcut: one entry per target subresource the session ever drew, never pruned (a few thousand).
	ForEachAsyncTarget(state, [&](uint64_t key, const auto&, uint32_t, uint32_t) {
		auto& history = m_async_targets[key];
		skipped       = skipped || AsyncTargetSkippedLately(history, frame);
		AsyncTargetNoteDrawn(history, frame);
	});
	return skipped;
}

void RenderExecutor::NoteAsyncTargetsSkipped(const DrawRenderState& state, uint64_t frame) {
	if (AsyncAnyTarget()) return;
	ForEachAsyncTarget(state, [&](uint64_t key, const auto&, uint32_t, uint32_t) {
		m_async_targets[key].last_skipped = frame;
	});
}

// KYTY_ASYNC_CLEAR_STALE (default on, "0": the old picture stays in the holes).
static bool AsyncClearStale() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_ASYNC_CLEAR_STALE");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// Whether the draw's viewport and scissor cover its whole color targets: not one tile of an atlas, whose other
// tiles must stay. Never a layered target: the draw may leave layers out, and only the first one is tracked.
static bool DrawCoversTargets(const CommandBuffer& buffer, const DrawRenderState& state) {
	const auto& ctx      = buffer.GetRegisters();
	const auto& vp       = ctx.GetScreenViewport();
	const auto& viewport = vp.viewports[0];
	return std::ranges::all_of(std::span {state.color_info, state.color_count}, [&](const auto& color) {
		const auto extent  = color.Extent();
		const auto scissor = calc_final_scissor(vp, ctx.GetScanModeControl(), extent, 0);
		const auto spans   = [](float offset, float scale, uint32_t size) {
			return offset - std::abs(scale) <= 0.5f && offset + std::abs(scale) >= static_cast<float>(size) - 0.5f;
		};
		return color.desc.view_info.layer_count == 1 && scissor.left <= 0 && scissor.top <= 0 &&
		       scissor.right >= static_cast<int>(extent.width) &&
		       scissor.bottom >= static_cast<int>(extent.height) &&
		       (ctx.GetClipControl().clip_disable || (spans(viewport.xoffset, viewport.xscale, extent.width) &&
		                                              spans(viewport.yoffset, viewport.yscale, extent.height)));
	});
}

void RenderExecutor::LogAsyncTargets(char kind, const DrawRenderState& state, uint64_t frame) {
	ForEachAsyncTarget(state, [&](uint64_t key, const TextureCache::ImageDesc& desc, uint32_t level, uint32_t layer) {
		int64_t age = -1;
		if (kind == 'S' || kind == 'G') {
			m_async_skipped_targets.try_emplace(key, frame);
		} else if (kind == 'R') {
			const auto skipped = m_async_skipped_targets.find(key);
			if (skipped == m_async_skipped_targets.end() || skipped->second == frame) return;
			age = static_cast<int64_t>(frame - skipped->second);
			m_async_skipped_targets.erase(skipped);
		}
		const auto found = m_async_targets.find(key);
		// T kind(S skipped, G skipped with a new target: AsyncGeometryPass, N waits: not drawn before, R first drawn
		//   after a skip, C drawn after clearing a stale color: AsyncColorIsStale) time frame address
		//   level layer guest_format width height last_drawn_frame(-1: never) frames_since_skip(R)
		//   color_count depth_written
		PerfStats::CompileLogLine("T %c %" PRIu64 " %" PRIu64 " %010" PRIx64 " %u %u %u %ux%u %" PRId64 " %" PRId64 " %u %d",
		                          kind, PerfStats::SteadyUs(), frame, desc.info.data.address, level, layer,
		                          static_cast<uint32_t>(desc.info.guest_format),
		                          std::max(desc.info.extent.width >> level, 1u),
		                          std::max(desc.info.extent.height >> level, 1u),
		                          found == m_async_targets.end() ? int64_t {-1}
		                                                         : static_cast<int64_t>(found->second.last_drawn),
		                          age, state.color_count,
		                          state.depth_info.image_id && state.depth_info.AttachmentWriteAspects() ? 1 : 0);
	});
}

void RenderExecutor::ExecutePreparedDraw(CommandBuffer& buffer,
                                         const DrawCallInfo& draw, DrawRenderState& state,
                                         const DrawEmitInfo&          emit,
                                         const DrawIndexBufferSource& index_source,std::span<const GuestComputeWrite> guest_writes) {
	auto&      ucfg                     = buffer.GetUserConfig();
	const bool primitive_restart_enable = state.primitive_restart_enable;
	if (CopyDepthToColor(buffer, draw, emit, state)) {
		return;
	}
	const auto  vertex_stages = state.VertexStages();
	const bool  mesh_active = state.vertex_info[0].stage.program->stage == ShaderType::Mesh;
	const bool  mesh_task   = mesh_active && state.vertex_info[0].indirect_draw;
	const auto& mesh        = state.vertex_info[0].mesh;
	const auto& limits      = m_context.GetGraphics().mesh_shader_properties;
	uint32_t    mesh_groups = 0;
	const bool  guest_mesh  = mesh_active && mesh.guest_auto;
	uint16_t    guest_mesh_index = 0;
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(mesh.fast_launch && (draw.indexed || primitive_restart_enable));
		if (guest_mesh && draw.indexed) {
			// shortcut: one 16-bit point index fits in the draw constants; wider draws need a bound host buffer.
			if (ucfg.GetPrimType()!=Prospero::PrimitiveType::kPointList || draw.index_count!=1 ||
			    primitive_restart_enable || index_source.guest_element_size!=sizeof(guest_mesh_index) ||
			    index_source.size!=sizeof(guest_mesh_index) || !index_source.host_data || emit.first_instance) {
				EXIT("GUEST_DRAW_REFUSED phase=mesh_point_index\n");
			}
			std::memcpy(&guest_mesh_index,index_source.host_data,sizeof(guest_mesh_index));
		}
		static std::atomic_bool restart_warned = false;
		if (primitive_restart_enable && !restart_warned.exchange(true, std::memory_order_relaxed)) {
			std::printf("Warning: primitive restart is not implemented for mesh shaders; "
			            "continuing draw (primitive=%u indexed=%u)\n",
			            static_cast<uint32_t>(ucfg.GetPrimType()), draw.indexed);
		}
		if (mesh.primitives_per_group == 0) {
			EXIT("unsupported mesh draw: primitive=%u indexed=%u restart=%u\n",
			     static_cast<uint32_t>(ucfg.GetPrimType()), draw.indexed, primitive_restart_enable);
		}
	}
	if (mesh_active && !mesh_task) {
		const auto primitives = mesh.InputPrimitiveCount(draw.index_count);
		if (primitives == 0 || draw.instance_count == 0) {
			return;
		}
		mesh_groups = (primitives - 1u) / mesh.primitives_per_group + 1u;
	}

	// Mesh shaders read the original guest indices in whole DWORDs by device address. Their buffer
	// exists before the descriptors bind, so creating it merges no buffer this draw binds.
	uint64_t index_begin = 0;
	uint64_t index_end   = 0;
	if (mesh_active && draw.indexed && !guest_mesh) {
		const auto size = static_cast<uint64_t>(draw.index_count) * index_source.guest_element_size;
		index_begin     = index_source.address & ~uint64_t {3};
		index_end       = (index_source.address + size + 3u) & ~uint64_t {3};
		(void)m_context.GetBufferCache().FindBuffer(index_begin, index_end - index_begin);
	}
	auto&                            bindings = m_graphics_bindings;
	std::array<PreparedBindings*, 4> descriptor_stages {};
	uint32_t                         stage_count = 0;
	for (uint32_t i = 0; i < vertex_stages.size(); i++) {
		PrepareBindings(state.vertex_info[i].stage, bindings.vertex[i]);
		descriptor_stages[stage_count++] = &bindings.vertex[i];
	}
	if (state.ps_active) {
		PrepareBindings(state.ps_input_info.stage, bindings.pixel);
		descriptor_stages[stage_count++] = &bindings.pixel;
	}
	const auto stages = std::span {descriptor_stages.data(), stage_count};
	PrepareGraphicsBindings(stages, std::span {state.color_info, state.color_count});
	PreparedVertexBuffers        vertex_bindings;
	PreparedIndexBuffer          index_binding;
	vk::DeviceAddress            mesh_indices = 0;
	std::pair<Buffer*, uint64_t> args_buffer {};
	uint64_t                     args_size = 0;
	{
		PerfStats::ScopedTimer   back_timer(PerfStats::Counter::BackVertexNs, PerfStats::BackProfEnabled());
		BufferCache::UploadBatch upload_batch(m_context.GetBufferCache(), true);
		if (!mesh_active) {
			AcquireVertexBuffers(buffer, state.vertex_info[0], vertex_bindings);
			index_binding = PrepareIndexBuffer(buffer, index_source);
		} else if (draw.indexed && !guest_mesh) {
			const auto [indices, offset] =
			    m_context.GetBufferCache().ObtainBuffer(index_begin, index_end - index_begin, false);
			mesh_indices = indices->BufferDeviceAddress() + offset + (index_source.address & 3u);
		}
		if (emit.indirect.address != 0) {
			args_size = static_cast<uint64_t>(emit.indirect.count - 1) * emit.indirect.stride +
			            (draw.indexed ? sizeof(vk::DrawIndexedIndirectCommand)
			                              : sizeof(vk::DrawIndirectCommand));
			const LateRead::Scope late_read(LateRead::Site::Indirect);
			args_buffer =
			    m_context.GetBufferCache().ObtainBuffer(emit.indirect.address, args_size, false);
			EXIT_IF((args_buffer.second & 3u) != 0);
		}
	}
	{
		// Discovery can read back PS5 metadata and submit the scheduler. Reserve draw buffers only
		// after image identities are final; attachment layout transitions follow buffer alias copies.
		// The vertex, index and indirect acquisitions above can join cache buffers: bind the shader
		// buffers after them, so a storage binding never names a buffer a join retired.
		BufferCache::UploadBatch upload_batch(m_context.GetBufferCache(), true);
		for (auto* stage: stages) {
			RebindBuffers(*stage);
		}
	}
	// Without the dynamic loop state the loop is a pipeline property: find out before the pipeline.
	bool depth_feedback = false;
	if (state.depth_info.image_id && !m_context.GetGraphics().attachment_feedback_loop_dynamic &&
	    m_context.GetGraphics().attachment_feedback_loop_enabled) {
		auto&      cache       = m_context.GetTextureCache();
		auto&      image       = cache.GetImage(state.depth_info.image_id);
		const auto draw_writes = state.depth_info.AttachmentWriteAspects();
		for (const auto* stage: stages) {
			for (const auto& binding: stage->images) {
				if (binding.image_id != state.depth_info.image_id ||
				    binding.desc.type != TextureCache::BindingType::Texture) continue;
				const auto native =
				    std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
				if (native == image.views.end()) continue;
				depth_feedback |= static_cast<bool>(DepthFeedbackAspects(
				    draw_writes, state.depth_info.desc.view_info, native->info));
			}
		}
	}
	// Aliased targets without an exact shared attachment draw one pass each, in slot order.
	const bool passes = state.aliased_passes != 0;
	const auto& depth = state.depth_info;
	if (depth.guest_htile_clear && passes) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_passes\n");
	if (passes) {
		std::array<GuestRange, ShaderVertexInputInfo::RES_MAX + 2> fixed_reads {};
		uint32_t                                                   fixed_count = 0;
		const auto& vertex_input = state.vertex_info[0];
		for (int i = 0; !mesh_active && i < vertex_input.buffers_num; i++) {
			fixed_reads[fixed_count++] = {vertex_input.buffers[i].addr,
			                              VertexBufferDescriptorSize(i, vertex_input)};
		}
		// The mesh shader fetches the guest indices by address even when 8-bit ones were expanded.
		if (draw.indexed && (index_source.host_data == nullptr || mesh_active)) {
			fixed_reads[fixed_count++] = {index_source.address, index_source.size};
		}
		// Every pass reads the indirect draw records again.
		if (args_size != 0) {
			fixed_reads[fixed_count++] = {emit.indirect.address, args_size};
		}
		const auto reason =
		    CheckAliasedColorPasses({state.color_info, state.color_count}, state.depth_info, stages,
		                            {fixed_reads.data(), fixed_count});
		if (!reason.empty()) {
			EXIT("aliased color targets: per-target passes: %s\n", reason.c_str());
		}
	}
	const uint32_t pass_count = passes ? state.color_count : 1u;
	std::array<PipelineCache::Pipeline*, RENDER_COLOR_ATTACHMENTS_MAX> pipelines {};
	std::array<RenderState, RENDER_COLOR_ATTACHMENTS_MAX>              renderings {};
	std::array<vk::ImageAspectFlags, RENDER_COLOR_ATTACHMENTS_MAX>     feedback {};
	auto& pipeline_cache = m_context.GetPipelineCache();
	const bool back_prof  = PerfStats::BackProfEnabled();
	// Orders of the last write to each color target, when one may hold a stale picture (AsyncColorIsStale).
	std::array<uint64_t, RENDER_COLOR_ATTACHMENTS_MAX> color_writes {};
	const bool may_clear   = pipeline_cache.AsyncEnabled() && !passes && state.color_count >= 2 &&
	                         state.depth_info.image_id && AsyncClearStale();
	bool       maybe_stale = false;
	const auto note_writes = [&] {
		for (uint32_t i = 0; i < state.color_count; i++) {
			const auto& image = m_context.GetTextureCache().GetImage(state.color_info[i].image_id);
			color_writes[i]   = image.IsBufferModified() ? 0 : image.gpu_write_seq;
		}
	};
	const auto stale = [&](uint64_t write) {
		auto& cache = m_context.GetTextureCache();
		return AsyncColorIsStale(write, cache.GetImage(state.depth_info.image_id).depth_clear_seq,
		                         cache.FrameStartWriteSeq());
	};
	const auto clear_stale = [&](RenderState& rendering) {
		for (uint32_t i = 0; i < state.color_count; i++) {
			rendering.color_attachments[state.color_info[i].target_slot].color_clear = stale(color_writes[i]);
		}
		if (PerfStats::CompileLogEnabled()) [[unlikely]] {
			LogAsyncTargets('C', state, pipeline_cache.Frame());
		}
	};
	if (pipeline_cache.AsyncEnabled()) {
		const auto colors = std::span {state.color_info, passes ? 1u : state.color_count};
		{
			PerfStats::ScopedTimer back_timer(PerfStats::Counter::BackPipelineNs, back_prof);
			pipelines[0] = pipeline_cache.FindGraphicsPipeline(buffer, state, colors, depth_feedback);
		}
		if (pipelines[0] == nullptr) {
			using PerfStats::Counter;
			const auto block = AsyncBlockReason(state, passes);
			if (block != Counter::Count) {
				PerfStats::Add(block, 1);
				if (block == Counter::AsyncBlockNotRedrawn && PerfStats::CompileLogEnabled()) [[unlikely]] {
					LogAsyncTargets('N', state, pipeline_cache.Frame());
				}
			} else if (pipeline_cache.SkipMissing(buffer, state, colors, depth_feedback)) {
				if (PerfStats::CompileLogEnabled()) [[unlikely]] {
					const auto frame = pipeline_cache.Frame();
					LogAsyncTargets(AsyncTargetsDrawnBefore(state, frame) ? 'S' : 'G', state, frame);
				}
				NoteAsyncTargetsSkipped(state, pipeline_cache.Frame());
				// Clear here, not only at the pass's first real draw: a compute pass may rewrite the target in place
				// before that draw, old picture included.
				if (may_clear) note_writes();
				if (may_clear && std::ranges::any_of(color_writes, stale) && DrawCoversTargets(buffer, state)) {
					RenderDepthInfo no_depth {};
					auto rendering = AcquireRenderTargets(buffer, state.color_info, state.color_count, no_depth,
					                                      feedback[0], stages);
					clear_stale(rendering);
					buffer.BeginRendering(rendering);
				}
				PerfStats::Add(Counter::AsyncSkipped, 1);
				static uint64_t last_frame = UINT64_MAX;
				if (const auto frame = pipeline_cache.Frame(); frame != last_frame) {
					last_frame = frame;
					PerfStats::Add(Counter::AsyncSkipFrames, 1);
				}
				return;
			}
		}
		if (PerfStats::CompileLogEnabled() && !m_async_skipped_targets.empty()) [[unlikely]] {
			LogAsyncTargets('R', state, pipeline_cache.Frame());
		}
		maybe_stale = NoteAsyncTargetsDrawn(state, pipeline_cache.Frame()) && may_clear;
		if (maybe_stale) note_writes();
	}
	const uint32_t layer_window = mesh_active ? state.vertex_info[0].mesh.layer_window : 0u;
	std::array<std::vector<RenderState>, RENDER_COLOR_ATTACHMENTS_MAX> layer_windows;
	for (uint32_t pass = 0; pass < pass_count; pass++) {
		auto* colors = passes ? state.color_info + pass : state.color_info;
		const auto count = passes ? 1u : state.color_count;
		if (pipelines[pass] == nullptr) {
			PerfStats::ScopedTimer back_timer(PerfStats::Counter::BackPipelineNs, back_prof);
			pipelines[pass] = &pipeline_cache.GetGraphicsPipeline(buffer, state, std::span {colors, count},
			                                                      depth_feedback);
		}
		PerfStats::ScopedTimer back_timer(PerfStats::Counter::BackTargetsNs, back_prof);
		renderings[pass] = AcquireRenderTargets(buffer, colors, count, state.depth_info, feedback[pass], stages);
		if (depth.guest_htile_clear &&
		    (!renderings[pass].depth_stencil_attachment.depth_clear ||
		     renderings[pass].width != depth.desc.info.extent.width ||
		     renderings[pass].height != depth.desc.info.extent.height ||
		     renderings[pass].num_layers != 1 || depth.desc.info.resources.layers != m_guest_htile_slice+1 ||
		     depth.desc.view_info.base_layer != m_guest_htile_slice || depth.desc.view_info.layer_count != 1)) {
			EXIT("GUEST_DRAW_REFUSED phase=depth_htile_clear_extent render=%ux%u+%u depth=%ux%u\n",
			     renderings[pass].width,renderings[pass].height,renderings[pass].num_layers,
			     depth.desc.info.extent.width,depth.desc.info.extent.height);
		}
		if (layer_window != 0 && renderings[pass].num_layers > layer_window) {
			layer_windows[pass] = SplitLayers(m_context.GetTextureCache(), {colors, count}, state.depth_info,
			                                  renderings[pass], layer_window);
		}
	}
	if (maybe_stale && std::ranges::any_of(color_writes, stale) && DrawCoversTargets(buffer, state)) {
		clear_stale(renderings[0]);
	}
	vk::DeviceAddress task_params = 0;
	if (mesh_task) {
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Mesh indirect draws: records read on the GPU by a task shader\n");
		}
		const MeshTaskParams params {
		    .records        = args_buffer.first->BufferDeviceAddress() + args_buffer.second,
		    .index_address  = mesh_indices,
		    .stride         = emit.indirect.stride,
		    .index_size     = index_source.guest_element_size,
		    .index_limit    = draw.index_count,
		    .primitive_size = mesh.InputPrimitiveSize(),
		    .group_step     = mesh.primitives_per_group * mesh.InputPrimitiveStep(),
		    .max_groups     = std::min(limits.maxMeshWorkGroupCount[0], REQUIRED_MESH_GROUP_COUNT),
		    .max_instances  = limits.maxMeshWorkGroupCount[1],
		    .max_total      = limits.maxMeshWorkGroupTotalCount,
		};
		auto& stream = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		task_params  = stream.BufferDeviceAddress() + stream.Copy(&params, sizeof(params), 8);
	}

	// Resource preparation above may synchronously finish and restart the scheduler. From this
	// point onward, every operation targets the current command buffer and cannot touch guest
	// memory.
	auto vk_buffer = buffer.Handle();
	using ShaderRecompiler::IR::PushData;
	vk::PipelineStageFlags shader_write_stages = {};
	for (const auto& stage: vertex_stages) {
		if (HasShaderBufferWrites(stage.stage)) {
			shader_write_stages |= ShaderPipelineStages(NativeShaderStage(stage.logical_stage));
		}
	}
	const bool guest_pixel_gds = m_guest_draw_resources && state.ps_active &&
	                             state.ps_input_info.stage.program->info.UsesOnlyGdsAppend();
	// The biased draw's leased writes are all pixel-stage writes, including storage images.
	if (state.ps_active && (HasShaderBufferWrites(state.ps_input_info.stage) || !guest_writes.empty() || guest_pixel_gds)) {
		shader_write_stages |= vk::PipelineStageFlagBits::eFragmentShader;
	}
	if (shader_write_stages) {
		CpSplitProf::NoteItemWrites();
	}
	// Buffer-writing draws between two guest sync points share their pass and one pair of
	// barriers, as their shader writes are unordered on the guest GPU too: the first draw waits
	// for earlier accesses, the pass end makes all the writes visible to later work.
	const auto sync_epoch   = GuestSyncEpoch();
	const bool chain_writes = shader_write_stages && guest_writes.empty() && !guest_pixel_gds && pass_count == 1 &&
	                          layer_windows[0].empty() && DrawWriteChaining();
	const bool chained      = chain_writes && buffer.DrawWritesChained(sync_epoch);
	if (buffer.DrawWritesStale(sync_epoch)) {
		m_context.GetCommandScheduler().EndRendering();
	}
	PerfStats::ScopedTimer record_timer(PerfStats::Counter::BackRecordNs, back_prof);
	GpuMarkers::Shaders mark_shaders {};
	if (GpuMarkers::g_enabled) [[unlikely]] {
		std::ranges::transform(vertex_stages, mark_shaders.begin(),
		                       [](const auto& stage) { return stage.stage.program->shader_hash; });
		if (state.ps_active) {
			mark_shaders.back() = state.ps_input_info.stage.program->shader_hash;
		}
	}
	for (uint32_t pass = 0; pass < pass_count; pass++) {
		auto& pipeline = *pipelines[pass];
		if (!mesh_active) {
			CommitVertexBuffers(vk_buffer, vertex_bindings);
		}
		CommitBindings(buffer, vk::PipelineBindPoint::eGraphics, pipeline, stages);
		if (!mesh_active) {
			CommitIndexBuffer(vk_buffer, index_binding);
		}
		if (mesh_active) {
			std::array<uint32_t, PushData::MeshDrawDwordCount> draw_data {};
			if (mesh_task) {
				draw_data[0] = static_cast<uint32_t>(task_params);
				draw_data[1] = static_cast<uint32_t>(task_params >> 32u);
			} else {
				draw_data = {
				    draw.index_count,
				    static_cast<uint32_t>(emit.vertex_offset),
				    index_source.guest_element_size,
				    guest_mesh ? uint32_t(guest_mesh_index) : static_cast<uint32_t>(mesh_indices),
				    guest_mesh ? 0u : static_cast<uint32_t>(mesh_indices >> 32u)};
			}
			vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0,
			                        sizeof(draw_data), draw_data.data());
		}
		if (state.ps_input_info.object_primitive_id) {
			const auto object_id = buffer.GetUserConfig().GetObjectId();
			vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages,
			                        PushData::ObjectIdDword * sizeof(uint32_t), sizeof(object_id), &object_id);
		}
		if (const auto planes = vertex_stages.back().user_clip_planes; planes != 0) {
			vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages,
			                        PushData::UserClipPlaneDword * sizeof(uint32_t),
			                        std::bit_width(planes) * 4u * sizeof(uint32_t),
			                        buffer.GetRegisters().GetUserClipPlanes().data());
		}

		{
			PerfStats::ScopedTimer back_timer(PerfStats::Counter::BackDynamicNs, back_prof);
			auto& dynamic_state = m_context.GetCommandScheduler().GetDynamicState();
			UpdateGraphicsDynamicState(buffer, dynamic_state, vertex_stages.back(), state.depth_info,
			                           renderings[pass]);
			dynamic_state.SetAttachmentFeedbackLoopAspects(feedback[pass]);
			dynamic_state.Commit(m_context.GetGraphics(), vk_buffer);
		}

		// The windows of a split draw are renderings of their own, on attachments whose layout and access
		// stay the same: nothing else orders them with the draws before and after, or with each other
		// when they sample an attachment.
		const bool split_layers = !layer_windows[pass].empty();
		if (pass != 0 || split_layers) {
			m_context.GetCommandScheduler().EndRendering();
			AttachmentPassBarrier(vk_buffer);
		}
		if (shader_write_stages && !chained) {
			// As for dispatches, buffer writes wait for earlier accesses to the memory. Each
			// aliased-target pass reruns the shaders, so every pass waits for the previous one.
			m_context.GetCommandScheduler().EndRendering();
			// A chain's later draws skip this barrier and may write from other stages than the
			// first one, so the barrier that opens a chain covers every graphics stage.
			const auto hazard_stages = chain_writes ? vk::PipelineStageFlags {vk::PipelineStageFlagBits::eAllGraphics}
			                                        : shader_write_stages;
			ShaderWriteHazardBarrier(vk_buffer, hazard_stages);
		}
		// A layered mesh draw above maxMeshOutputLayers runs once per window of layers.
		const std::span<const RenderState> targets = split_layers
		                                                 ? std::span<const RenderState> {layer_windows[pass]}
		                                                 : std::span<const RenderState> {&renderings[pass], 1};
		auto&   occlusion_queries = m_context.GetOcclusionQueries();
		int32_t first_query       = -1;
		for (uint32_t window = 0; window < targets.size(); window++) {
			if (layer_window != 0) {
				const uint32_t layers = window * layer_window | targets[window].num_layers << 16u;
				vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages,
				                        PushData::MeshLayerBaseDword * sizeof(uint32_t), sizeof(layers),
				                        &layers);
			}
			buffer.BeginRendering(targets[window]);
			if (depth.rect_clear_aspects && depth.clear_rect.extent.width != 0 && depth.clear_rect.extent.height != 0) {
				const auto& words = targets[window].depth_stencil_attachment.clear_value;
				vk::ClearAttachment clear {depth.rect_clear_aspects};
				clear.clearValue.depthStencil = vk::ClearDepthStencilValue {std::bit_cast<float>(words[0]), words[1]};
				const vk::ClearRect area {depth.clear_rect, 0, targets[window].num_layers};
				vk_buffer.clearAttachments(1, &clear, 1, &area);
			}
			if (window == 0) {
				vk_buffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline.pipeline);
			}
			// Every aliased-target pass rasterizes the same samples: only the first one counts them. The
			// first window reserves the queries of the others.
			const int32_t occlusion_query =
			    pass != 0 || (window != 0 && first_query < 0)
			        ? -1
			        : occlusion_queries.Begin(vk_buffer, static_cast<uint32_t>(targets.size()) - window);
			if (window == 0) {
				first_query = occlusion_query;
			}
			m_guest_draw_emitted = true;
			const GpuMarkers::Mark mark(vk_buffer, mesh_active ? "mesh draw" : args_buffer.first != nullptr ? "indirect draw" : "draw",
			                            mark_shaders);
			if (mesh_task) {
				vk_buffer.drawMeshTasksEXT(emit.indirect.count, 1, 1);
			} else if (mesh_active) {
				const MeshGridLimits grid {std::min(limits.maxMeshWorkGroupCount[0], REQUIRED_MESH_GROUP_COUNT),
				                           limits.maxMeshWorkGroupCount[1], limits.maxMeshWorkGroupTotalCount};
				ForEachMeshSlice(mesh_groups, draw.instance_count, grid, [&](const MeshSlice& slice) {
					if (slice.base_group != 0 || slice.base_instance != 0 || targets.size() > 1) {
						const std::array<uint32_t, 2> bases {slice.base_group, slice.base_instance};
						vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages,
						                        PushData::MeshBaseGroupDword * sizeof(uint32_t),
						                        sizeof(bases), bases.data());
					}
					vk_buffer.drawMeshTasksEXT(slice.groups, slice.instances, 1);
				});
				if (guest_mesh && draw.indexed) {
					static std::atomic_flag logged = ATOMIC_FLAG_INIT;
					if (!logged.test_and_set(std::memory_order_relaxed)) {
						std::fprintf(stderr,"GUEST_MESH_INDEXED_POINT recorded index=%u instances=%u\n",
						             unsigned(guest_mesh_index),draw.instance_count);
					}
				}
			} else if (args_buffer.first == nullptr) {
				EmitDrawPrimitives(ucfg, vk_buffer, draw, emit);
			} else if (draw.indexed) {
				vk_buffer.drawIndexedIndirect(args_buffer.first->Handle(), args_buffer.second,
				                              emit.indirect.count, emit.indirect.stride);
			} else {
				vk_buffer.drawIndirect(args_buffer.first->Handle(), args_buffer.second,
				                       emit.indirect.count, emit.indirect.stride);
			}
			occlusion_queries.End(vk_buffer, occlusion_query);
			if (split_layers) {
				m_context.GetCommandScheduler().EndRendering();
				AttachmentPassBarrier(vk_buffer);
			}
		}
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Draws);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DrawInstances, draw.instance_count);

	if (chain_writes) {
		buffer.DeferDrawWrites(shader_write_stages, sync_epoch);
	} else if (shader_write_stages) {
		m_context.GetCommandScheduler().EndRendering();
		ShaderWriteBarrier(vk_buffer, shader_write_stages);
	}
	if (guest_pixel_gds) {
		auto barrier = MakeGdsDependency(m_context.GetBufferCache().GetGdsBuffer()->Handle());
		barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
		vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader, vk::PipelineStageFlagBits::eHost,
		                          {}, 0, nullptr, 1, &barrier, 0, nullptr);
		static std::atomic_flag logged = ATOMIC_FLAG_INIT;
		if (!logged.test_and_set(std::memory_order_relaxed)) {
			std::fprintf(stderr,"GUEST_DRAW_GDS_APPEND_RECORDED shader=%016llx\n",
			             static_cast<unsigned long long>(state.ps_input_info.stage.program->shader_hash));
		}
	}
	if (!guest_writes.empty()) {
		const auto owner=m_context.GuestComputeOwner();
		EXIT_IF(!owner || !shader_write_stages || !m_guest_draw_emitted);
		PublishGuestComputeResources(*owner,guest_writes);
		static std::atomic<uint32_t> logged{0};
		const bool has_image=std::ranges::any_of(guest_writes,&GuestComputeWrite::image);
		const uint32_t publication_flag=has_image ? 4u : (guest_writes.size()>1 ? 2u : 1u);
		if (!(logged.fetch_or(publication_flag,std::memory_order_relaxed)&publication_flag)) {
			for (const auto& write:guest_writes)
				std::fprintf(stderr,"GUEST_DRAW_%s_PUBLISHED address=%llx bytes=%llu\n",write.image ? "IMAGE" : "BUFFER",
				             static_cast<unsigned long long>(write.address),static_cast<unsigned long long>(write.size));
		}
	}
}

// Vulkan offsets for a prepared draw, or nullopt when its indirect records need the CPU:
// quad-list draws for counts, mesh draws without the task shader (KYTY_MESH_INDIRECT_GPU, payload
// room), and vertex shaders whose user data the packet patches, unless their program loads those
// slots from the records' bases (KYTY_INDIRECT_DRAW_GPU) and, for a tessellated draw's local
// shader, the HS, which shares that user data but has no bases, reads neither slot. Indirect
// records carry their own offsets.
static std::optional<DrawEmitInfo> ResolveDrawEmit(const HW::UserConfig& ucfg,
                                                   const std::array<ShaderVertexInputInfo, 3>& stages,
                                                   DrawOffsetSource        source,
                                                   int32_t                 first_vertex,
                                                   uint32_t                first_instance,
                                                   const DrawIndirectArgs& indirect) {
	const auto& vs = stages[0];
	if (indirect.address != 0) {
		const bool mesh = vs.stage.program->stage == ShaderType::Mesh;
		const auto hs_reads = [&](uint8_t slot) {
			// HS user SGPRs start at s8 of its user data (PrepareTessellationPrograms).
			const auto& hs = *stages[1].stage.program;
			return slot != ShaderIndirectOffsets::None &&
			       std::ranges::find(hs.info.user_data_registers,
			                         hs.user_data_base + 8u + slot) != hs.info.user_data_registers.end();
		};
		if (ucfg.GetPrimType() == Prospero::PrimitiveType::kQuadListLegacy ||
		    ((mesh || indirect.offsets != ShaderIndirectOffsets {}) &&
		     (!vs.indirect_draw || vs.indirect_offsets != indirect.offsets)) ||
		    (vs.indirect_draw && vs.stage.program->stage == ShaderType::Local &&
		     (hs_reads(indirect.offsets.vertex) || hs_reads(indirect.offsets.instance)))) {
			return std::nullopt;
		}
		return DrawEmitInfo {.indirect = indirect};
	}
	const auto index_offset = source == DrawOffsetSource::IndirectArgs ? 0u : ucfg.GetIndexOffset();
	const auto [vertex_offset, instance_offset] =
	    ResolveDrawOffsets(index_offset, vs, first_vertex, first_instance);
	return DrawEmitInfo {vertex_offset, instance_offset};
}

// KYTY_PERF_STATS ("PERF cpindirect"): drain and body of a draw PipelineDraw left to the GPU thread
// for its arguments, counted by class (timed with KYTY_CP_INDIRECT_PROF).
template <typename Body>
static bool RunArgsFallback(Body&& body) {
	const auto c = std::exchange(t_args_class, CpPipeline::ArgsClass::Count);
	if (c == CpPipeline::ArgsClass::Count || !PerfStats::Enabled()) {
		CpPipeline::Drain();
		return body();
	}
	if (!CpPipeline::IndirectProfEnabled()) {
		CpPipeline::Drain();
		const bool done = body();
		CpPipeline::NoteArgsFallback(c == CpPipeline::ArgsClass::GpuRecords && !done ? CpPipeline::ArgsClass::GpuRefused : c,
		                             0, 0, 0);
		return done;
	}
	const auto now = [] { return std::chrono::steady_clock::now(); };
	const auto ns  = [](auto d) {
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
	};
	const auto t0 = now();
	CpPipeline::Drain();
	const auto t1    = now();
	t_args_lookup_ns = 0;
	t_args_timing    = true;
	const bool done  = body();
	t_args_timing    = false;
	const auto whole = ns(now() - t1);
	const bool refused = c == CpPipeline::ArgsClass::GpuRecords && !done; // the CPU walk follows
	CpPipeline::NoteArgsFallback(refused ? CpPipeline::ArgsClass::GpuRefused : c, ns(t1 - t0), t_args_lookup_ns,
	                             whole - std::min(whole, t_args_lookup_ns));
	return done;
}

bool RenderExecutor::DrawIndex(uint64_t submit_id, CommandBuffer& buffer,
                               const DrawIndexArgs& args, std::shared_ptr<GpuCodeSelection>* selection) {
	EXIT_NOT_IMPLEMENTED(buffer.GetUserConfig().HasUnsupportedStereoDrawState());
	if (Common::GuestMemory::base != 0) return GuestDraw(submit_id, buffer, &args, nullptr, selection);
	CpSplitProf::ItemScope split_item(CpSplitProf::ItemKind::Draw);
	if (CpPipeline::FrontActive() && PipelineDraw(buffer, &args, nullptr)) {
		return true;
	}
	return RunArgsFallback([&] { return DrawIndexBody(submit_id, buffer, args, nullptr, nullptr, DrawPrepared::No); });
}

// `prepared`, or a value-initialized local state, which KYTY_DRAW_STATE_IN_PLACE=0 builds in both cases.
[[gnu::noinline]] static DrawRenderState& DrawStateOf(DrawRenderState*                prepared,
                                                      std::optional<DrawRenderState>& local,
                                                      ShaderIndirectOffsets offsets, uint32_t count) {
	if (prepared == nullptr || DrawStateInPlaceMode() == 0) {
		auto& state            = local.emplace();
		state.indirect_offsets = offsets;
		state.indirect_count   = count;
	}
	return prepared != nullptr ? *prepared : *local;
}

// `prepared`: the draw's programs were already looked up into it (KYTY_CP_PIPELINE); `record`: run
// from a pipeline record.
// Counts each body run by its result (PERF entries); false suspends the PM4 slice on the biased route.
bool RenderExecutor::DrawIndexBody(uint64_t submit_id, CommandBuffer& buffer, const DrawIndexArgs& args, DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage) {
	const bool drawn=DrawIndexBodyImpl(submit_id,buffer,args,prepared,record,stage);
	PerfStats::Add(drawn ? PerfStats::Counter::DrawBodyTrue : PerfStats::Counter::DrawBodyFalse,1);
	return drawn;
}

bool RenderExecutor::DrawIndexBodyImpl(uint64_t submit_id, CommandBuffer& buffer,
                                   const DrawIndexArgs& args, DrawRenderState* prepared,
                                   CpPipeline::DrawRecord* record, DrawPrepared stage) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer perf_timer(PerfStats::Counter::DrawNs, PerfStats::Counter::DrawCount);
	PerfStats::NoteWork();

	EXIT_IF(buffer.IsInvalid());
	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().StartOperation();
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	RenderContextLock lock(m_context.GetMutex());
	if (args.index_count == 0 || (args.instance_count == 0 && args.indirect.address == 0)) {
		return true;
	}

	if (prepared == nullptr) {
		if (ConsumeMetadataColorOperation(buffer) ||
		    DepthStencilCopy(buffer) ||
		    ResolveColorTargets(buffer)) {
			ResetBindings();
			return true;
		}

		if (!DrawHasValidVertexShader(sh_ctx)) {
			return true;
		}
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndex():Shader:\n");
		uc_print("GraphicsRenderDrawIndex():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndex():Parameters:\n"
		     "\t index_type_and_size = 0x%08" PRIx32 "\n"
		     "\t index_count         = 0x%08" PRIx32 "\n"
		     "\t index_addr          = 0x%016" PRIx64 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t base_vertex         = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.index_type_and_size, args.index_count,
		     reinterpret_cast<uint64_t>(args.index_addr), args.instance_count,
		     static_cast<uint32_t>(args.base_vertex), args.first_instance);
	}

	uc_check(ucfg);

	hw_check(buffer);

	std::optional<DrawRenderState> local_state;
	DrawRenderState&               state = DrawStateOf(prepared, local_state, args.indirect.offsets,
	                                                   MeshIndirectGpuEnabled() ? args.indirect.count : 0);
	if (prepared == nullptr) {
		NotePatchDraw(ucfg);
	}
	if (prepared == nullptr && !GetDrawTopology(ucfg, state.topology)) {
		return true;
	}

	DrawIndexBufferSource index_source {};
	index_source.address = reinterpret_cast<uint64_t>(args.index_addr);
	switch (static_cast<Prospero::IndexType>(args.index_type_and_size)) {
		case Prospero::IndexType::kIndex16: index_source.guest_element_size = 2; break;
		case Prospero::IndexType::kIndex32: index_source.guest_element_size = 4; break;
		case Prospero::IndexType::kIndex8: index_source.guest_element_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", args.index_type_and_size);
	}
	auto index_count  = args.index_count;
	index_source.size = static_cast<uint64_t>(index_count) * index_source.guest_element_size;
	if (args.indirect.address != 0 && index_source.size >= UNBOUNDED_INDEX_SIZE) {
		const bool cpu_expanded = index_source.guest_element_size == 1;
		index_source.size       = Libs::LibKernel::Memory::ClampRangeSize(
		    index_source.address, cpu_expanded ? INDEX8_SIZE_IF_UNBOUNDED : INDEX_SIZE_IF_UNBOUNDED,
		    !cpu_expanded);
		index_count = static_cast<uint32_t>(index_source.size / index_source.guest_element_size);
		if (index_count == 0) {
			return false; // nothing mapped at the index base: the records' own addresses decide
		}
	}
	std::vector<uint32_t> restart_indices;
	state.primitive_restart_enable = ResolvePrimitiveRestart(buffer, index_source, restart_indices);

	std::vector<uint16_t> expanded_indices;
	const auto expand_indices = [&](const uint8_t* src) {
		expanded_indices.resize(index_count);
		for (uint32_t i = 0; i < index_count; i++) {
			expanded_indices[i] =
			    state.primitive_restart_enable && src[i] == 0xffu ? 0xffffu : src[i];
		}
		index_source.host_data = expanded_indices.data();
		index_source.size      = expanded_indices.size() * sizeof(uint16_t);
	};
	if (!restart_indices.empty()) {
		index_source.host_data      = restart_indices.data();
		index_source.size           = restart_indices.size() * sizeof(uint32_t);
		index_source.host_indices32 = true;
	} else if (index_source.guest_element_size == 1 && Common::GuestMemory::base == 0) {
		EXIT_NOT_IMPLEMENTED(args.index_addr == nullptr);
		expand_indices(static_cast<const uint8_t*>(args.index_addr));
	}

	const DrawCallInfo draw {true, index_count, args.instance_count};
	if (!PrepareDrawRenderState(buffer, draw, state, record, stage)) {
		ResetBindings();
		return true;
	}

	// Biased draws: the indices are one copy from the draw's lease batch; the GPU gets exactly those bytes.
	const auto end_scope = [](RenderContext* context) { context->EndGuestComputeResources(); context->SetGuestDrawTargets(nullptr); };
	std::unique_ptr<RenderContext, decltype(end_scope)> guest_scope(nullptr, end_scope);
	std::vector<GuestComputeWrite> guest_writes;
	std::vector<uint8_t> guest_indices;
	if (Common::GuestMemory::base != 0) {
		if (BeginGuestDrawResources(submit_id, state, guest_writes, {index_source.address, index_source.size}) != LibKernel::Memory::DirectCpuStatus::Ready) {
			ResetBindings();
			return false;
		}
		if (m_context.GuestComputeOwner()) guest_scope.reset(&m_context);
		guest_indices.resize(index_source.size);
		const auto read = guest_scope ? m_context.GuestComputeOwner()->CopyBacking(index_source.address, guest_indices) : LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		if (read != LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=index_read address=%llx size=%llx status=%u\n", static_cast<unsigned long long>(index_source.address), static_cast<unsigned long long>(index_source.size), unsigned(read));
		if (index_source.guest_element_size == 1) expand_indices(guest_indices.data());
		else index_source.host_data = guest_indices.data();
	}
	LogDrawStateIfNeeded(buffer, draw, state, args.index_type_and_size,
	                     args.index_addr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info, args.offset_source,
	                                  args.base_vertex, args.first_instance, args.indirect);
	if (emit) {
		ExecutePreparedDraw(buffer, draw, state, *emit, index_source, guest_writes);
	}
	ResetBindings();
	if(guest_scope && KeepDrawScopeForReadback(state,guest_writes)) (void)guest_scope.release();
	return emit.has_value();
}

bool RenderExecutor::KeepDrawScopeForReadback(const DrawRenderState& state,std::span<const GuestComputeWrite> writes) const {
    constexpr bool enabled = Common::GuestMemory::FexBuild; // frozen at its validated value
    if(!enabled || !m_guest_draw_emitted || !writes.empty() || state.color_count!=1 || state.depth_info.image_id ||
       !m_guest_htile.Empty() || !m_guest_draw_resources || m_guest_draw_resources->size()!=1 ||
       !m_guest_clears || std::ranges::any_of(*m_guest_clears,&GuestCmaskClear::ready)) return false;
    const auto& color=state.color_info[0];
    const auto& lease=m_guest_draw_resources->front();
    return color.image_id && !color.desc.info.HasMetadata() && !color.desc.info.IsDepth() &&
           color.desc.info.data==GuestRange{lease.GuestAddress(),lease.Width()};
}

void RenderExecutor::FinishGuestDrawResources() {
    if (!m_guest_draw_resources || m_guest_draw_resources->empty()) return;
    auto& textures=m_context.GetTextureCache();
    auto& scheduler=m_context.GetCommandScheduler();
    const bool readback_in_scope=m_context.HasGuestDrawTargets();
    std::vector<uint64_t> published;
    // An abandoned draw publishes nothing: a CMASK clear its target lookup materialized stays
    // encoded in the unchanged guest metadata and is rebuilt by the next lookup.
    if (m_guest_draw_emitted) {
        if (!m_guest_htile.Empty()) {
            using namespace LibKernel::Memory;
            auto stored=m_guest_htile_attachments;
            const bool has_stencil=stored.back().lease!=nullptr;
            auto attachments=std::span(stored).first(has_stencil ? 3 : 2);
            std::array<std::vector<uint8_t>,2> staged;
            const auto planes=attachments.first(attachments.size()-1);
            auto& htile=attachments.back();
            for (size_t i=0;i<planes.size();++i) {
                const auto& attachment=planes[i];
                const auto address=attachment.lease->GuestAddress();
                // Every plane is captured before the draw: one without before stops the emulator.
                if (attachment.before.empty()) {
                    EXIT("GUEST_DRAW_REFUSED phase=x86_depth_keep_lost plane=%zu address=%llx\n",i,static_cast<unsigned long long>(address));
                }
                if (address==m_guest_depth_unwritten || address==m_guest_stencil_unwritten) continue;
                staged[i].resize(attachment.before.size());
            }
            textures.StageGuestDrawReadbacks(planes,std::span(staged).first(planes.size()),*htile.lease);
            for (size_t i=0;i<planes.size();++i) {
                if (staged[i].empty()) continue;
                auto& attachment=planes[i];
                if (m_guest_htile_slice!=0) {
                    const auto active=GuestHtileLastSlice(std::span(staged[i]),m_guest_htile_slice);
                    if (i!=0 || active.empty()) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_readback_slice\n");
                    // The depth round-trip can change inactive pixels even when the draw only binds the other slice.
                    std::copy_n(attachment.before.begin(),staged[i].size()-active.size(),staged[i].begin());
                }
                attachment.after=staged[i];
            }
            std::vector<uint32_t> expanded;
            if (m_guest_htile_clear) {
                if (attachments.front().after.empty()) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_missing_z\n");
                expanded=m_guest_htile_words;
                const auto keys=GuestHtileLastSlice(std::span(expanded),m_guest_htile_slice);
                if (keys.empty() || expanded.size()*sizeof(uint32_t)!=htile.before.size()) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_publish_slice\n");
                std::ranges::fill(keys,GuestHtileZExpandedWord);
                htile.after={reinterpret_cast<const uint8_t*>(expanded.data()),htile.before.size()};
            }
            DirectCpuStatus status=DirectCpuStatus::RetryAuthority;
            GpuCodeRefusal refusal{};
            GpuCodeRefusal first_epoch_busy{};
            GpuCodeRefusal last_epoch_busy{};
            unsigned attempts=0,reads_served=0;
            // A ReadMemory served below must not write under a lease this draw still holds, whatever the alias.
            // The commit compares and writes the attachments captured with a before (the keys always).
            std::array<DirectGpuDrawAttachment,3> committed{};
            size_t committed_count=0;
            for (const auto& attachment:attachments) if (!attachment.before.empty()) committed[committed_count++]=attachment;
            const auto publish_start=std::chrono::steady_clock::now();
            const auto publish_deadline=publish_start+Libs::LibKernel::Memory::GuestStallLimit;
            // Retain the retired bytes during brief contention. Replaying the draw would repeat GPU effects.
            do {
                refusal={};
                {
                    const GpuCodeRefusalScope scope(refusal);
                    status=CommitDirectGpuDrawAttachments(std::span(committed).first(committed_count));
                }
                if (refusal.site && std::string_view(refusal.site)=="authority.retry.epoch_try" && refusal.details[1]) {
                    if (!first_epoch_busy.site) first_epoch_busy=refusal;
                    last_epoch_busy=refusal;
                }
                ++attempts;
                if (status!=DirectCpuStatus::RetryAuthority && status!=DirectCpuStatus::RetryMutation) break;
                // A Runtime release can hold E or the VM operation lock while waiting for its unmap.
                using Selection=GuestGpu::RuntimeUnmapSelection;
                const auto selection=status==DirectCpuStatus::RetryAuthority ? Selection::Either : Selection::ReleaseOnly;
                const auto served=std::chrono::steady_clock::now()<publish_deadline ? m_context.GetGpu().ProcessOneRuntimeUnmap(publish_deadline,selection) : CommandOriginGuest::Unknown;
                if (served==CommandOriginGuest::RuntimeReleaseUnmap) {
                    static std::atomic_uint logged=0;
                    if (logged.fetch_add(1,std::memory_order_relaxed)<8) std::fprintf(stderr,"GUEST_HTILE_RUNTIME_RELEASE_UNMAP acknowledged=1\n");
                } else if (served==CommandOriginGuest::FreshRuntimeUnmap) {
                    static std::atomic_uint logged=0;
                    if (logged.fetch_add(1,std::memory_order_relaxed)<8) std::fprintf(stderr,"GUEST_HTILE_FRESH_UNMAP acknowledged=1 attempts=%u\n",attempts);
                } else if (served==CommandOriginGuest::ReadMemory) {
                    static std::atomic_uint logged=0;
                    if (logged.fetch_add(1,std::memory_order_relaxed)<8) std::fprintf(stderr,"GUEST_HTILE_READ_MEMORY served=%u attempts=%u\n",reads_served+1,attempts);
                    ++reads_served;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (std::chrono::steady_clock::now()<publish_deadline);
            if (status!=DirectCpuStatus::Ready) {
                const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-publish_start).count();
                m_context.GetGpu().LogRetryWitness("GUEST_HTILE_EPOCH","GUEST_HTILE_QUEUE",first_epoch_busy,last_epoch_busy);
                // A retry status here means the bound expired, not a refusal of the draw.
                const bool timeout=status==DirectCpuStatus::RetryAuthority || status==DirectCpuStatus::RetryMutation;
                EXIT("GUEST_DRAW_REFUSED phase=%s status=%u site=%s detail=%s value0=%llu attempts=%u elapsed_ms=%lld reads_served=%u\n",
                     timeout ? "depth_htile_publish_timeout" : "depth_htile_publish",unsigned(status),refusal.site ? refusal.site : "absent",refusal.literal ? refusal.literal : "absent",
                     static_cast<unsigned long long>(refusal.details[0]),attempts,static_cast<long long>(elapsed),reads_served);
            }
            static std::atomic_uint logged[2]{};
            if (logged[has_stencil].fetch_add(1,std::memory_order_relaxed) < 16) {
                std::fprintf(stderr,"GUEST_HTILE_DRAW mode=%s htile=%llx+%llx z=%llx z_published=%u s_published=%u attempts=%u planes=%zu slice=%u\n",
                             m_guest_htile_clear ? "materialized" : "expanded",
                             static_cast<unsigned long long>(htile.lease->GuestAddress()),
                             static_cast<unsigned long long>(htile.lease->Width()),
                             static_cast<unsigned long long>(m_guest_htile_depth),
                             unsigned(!attachments.front().after.empty()),unsigned(has_stencil && !attachments[1].after.empty()),attempts,attachments.size()-1,m_guest_htile_slice);
            }
        }
        for (const auto& lease:*m_guest_draw_resources) {
            const auto address=lease.GuestAddress();
            if (!m_guest_htile.Empty() && std::ranges::any_of(m_guest_htile_attachments,
                [&](const auto& attachment) { return attachment.lease==&lease; })) continue;
            if (address!=m_guest_depth_unwritten && textures.DownloadGuestDraw(lease)) {
                published.push_back(address);
            }
        }
        // A clear plan publishes expanded keys only over color bytes this draw published.
        if (m_guest_clears) for (auto& plan:*m_guest_clears) if (plan.ready && std::ranges::find(published,plan.source.data.address)!=published.end()) textures.PublishGuestCmaskClear(plan);
    }
    if(readback_in_scope) {
        // The target copy retires with the draw before releasing the descriptor inputs.
        m_context.EndGuestComputeResources();
        m_context.SetGuestDrawTargets(nullptr);
        if(!published.empty() && PerfStats::BindProfEnabled())
            PerfStats::Add(PerfStats::Counter::GuestDrawReadbackInScope,1);
    }
    const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site,m_guest_draw_emitted ? RefreshProf::DropDrawEnd : RefreshProf::DropDrawEndAbandoned);
    for (const auto& lease:*m_guest_draw_resources) {
        for (const auto& alias:lease.Aliases()) {
            textures.UnmapMemory(alias.address,alias.size);
            m_context.GetBufferCache().RetireGuestDrawBacking(alias.address,alias.size);
        }
    }
    if (RenderContext::ReuseGuestDrawScopeRetirement() && scheduler.TryDrainRetiredReleases()) {
        if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestDrawFinishRetirementReuses,1);
        return;
    }
    const auto tick=scheduler.CurrentTick();
    m_context.WaitGuestScopeTick(tick,"draw_finish"); scheduler.Wait(tick); scheduler.WaitRetired(tick); scheduler.WaitPriorityOperations(tick); scheduler.PopPendingOperations();
}
// Prints what the shader binary declares, so a resource-domain refusal names the resources to port.
static void PrintGuestDrawCodeMetadata(const char* stage,const ComputeCodeSnapshot& code) {
    const auto& data=code.metadata; const auto* users=data.user_data;
    uint32_t live_direct=0;
    if (users && users->direct_resource_offset) for (uint32_t i=0;i<std::min<uint32_t>(users->direct_resource_count,32);++i) if (users->direct_resource_offset[i]!=ILLEGAL_DIRECT_OFFSET) live_direct|=1u<<i;
    std::fprintf(stderr,"GUEST_DRAW_CODE_METADATA stage=%s address=%llx type=%u scratch_dwords=%u user_data=%u eud_dwords=%u srt_dwords=%u direct_count=%u direct_live_mask=%x sharp_counts=%u,%u,%u,%u\n",stage,static_cast<unsigned long long>(code.guest_address),unsigned(data.type),data.scratch_size_dwords,unsigned(users!=nullptr),users ? unsigned(users->eud_size_dw) : 0u,users ? unsigned(users->srt_size_dw) : 0u,users ? unsigned(users->direct_resource_count) : 0u,live_direct,users ? unsigned(users->sharp_resource_count[0]) : 0u,users ? unsigned(users->sharp_resource_count[1]) : 0u,users ? unsigned(users->sharp_resource_count[2]) : 0u,users ? unsigned(users->sharp_resource_count[3]) : 0u);
}
bool GuestPixelDrawWriteBufferSupported(std::size_t index,const ShaderRecompiler::IR::DescriptorValue& value) noexcept {
	const auto& words=value.dwords;
	constexpr std::array strides{0u,8u,12u};
	return index>0 && index<strides.size() && value.dword_count==4 && (words[0] || (words[1]&0xffffu)) && !(words[0]&7u) &&
	       (words[1]>>16)==strides[index] && words[2]==0x100000u && words[3]==0x5204u;
}

static bool GuestPixelDrawWriteImageShape(std::size_t index,const ShaderRecompiler::IR::DescriptorValue& value) noexcept {
	const auto& words=value.dwords;
	// The observed R32_UINT 128x128 storage view has one 64 KiB tile, one mip and no metadata.
	return index==0 && value.dword_count==8 && (words[0] || (words[1]&0xffu)) && !(words[0]&0xffu) &&
	       (words[1]&~0xffu)==0xc1400000u && words[2]==0x001fc01fu && words[3]==0x91b00204u &&
	       words[4]==0 && words[5]==0x00700000u && words[6]==0 && words[7]==0;
}

bool GuestPixelDrawWriteImageSupported(std::size_t index,const ShaderRecompiler::IR::ImageResource& image,const ShaderRecompiler::IR::DescriptorValue& value) noexcept {
	using namespace ShaderRecompiler;
	if (!GuestPixelDrawWriteImageShape(index,value) || !image.written ||
	    image.resource_class!=IR::ImageResourceClass::Storage || image.descriptor_index==UINT32_MAX ||
	    image.atomic64 || image.heap) return false;
	if (!image.atomic) return !image.read;
	return image.read && image.descriptor_index==0 && image.numeric_class==Prospero::TextureNumericClass::Uint &&
	       image.dimension==Decoder::ImageDimension::Dim2D && image.mip_mode==IR::ImageMipMode::None &&
	       image.mip_count==1 && !image.r128 && !image.depth_compare;
}

// Biased draws use one lease batch over shader resources and vertex fetch, opened after the target leases.
LibKernel::Memory::DirectCpuStatus RenderExecutor::BeginGuestDrawResources(uint64_t submit_id,const DrawRenderState& state,std::vector<GuestComputeWrite>& writes,GuestRange index) {
	using namespace LibKernel::Memory;
	const auto print=[](const char* stage,const char* kind,size_t index,const ShaderRecompiler::IR::DescriptorValue& value) {
		std::fprintf(stderr,"GUEST_DRAW_RESOURCE stage=%s kind=%s index=%zu descriptor=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x dwords=%u\n",stage,kind,index,value.dwords[0],value.dwords[1],value.dwords[2],value.dwords[3],value.dwords[4],value.dwords[5],value.dwords[6],value.dwords[7],value.dword_count);
	};
	std::array<GuestResourceStage,4> stages{};
	size_t stage_count=0;
	const auto add_stage=[&](const char* name,const ShaderStageRuntime& stage,bool pixel) {
		if (!stage || stage_count==stages.size()) EXIT("GUEST_DRAW_REFUSED phase=resource_stage stage=%s\n",name);
		const auto& program=*stage.program;
		const auto& resources=*stage.resources;
		if (program.has_address_writes || program.scratch_dwords) EXIT("GUEST_DRAW_REFUSED phase=resource_writes stage=%s address_writes=%u scratch=%u\n",name,unsigned(program.has_address_writes),program.scratch_dwords);
		for (size_t i=0;i<program.info.buffers.size();++i) if (program.info.buffers[i].written) {
			if (pixel && !state.aliased_passes && i<resources.buffers.size() &&
			    program.info.buffers[i].descriptor_index!=UINT32_MAX && GuestPixelDrawWriteBufferSupported(i,resources.buffers[i])) continue;
			if (i<resources.buffers.size()) print(name,"buffer",i,resources.buffers[i]);
			std::fflush(stderr);
			EXIT("GUEST_DRAW_REFUSED phase=resource_writes stage=%s buffer=%zu\n",name,i);
		}
		for (size_t i=0;i<program.info.images.size();++i) if (const auto& image=program.info.images[i];image.written) {
			if (pixel && !state.aliased_passes && i<resources.images.size() &&
			    GuestPixelDrawWriteImageSupported(i,image,resources.images[i])) {
				if (image.atomic && !(m_context.GetGraphics().GetFormatProperties(vk::Format::eR32Uint).optimalTilingFeatures &
				                      vk::FormatFeatureFlagBits::eStorageImageAtomic)) {
					EXIT("GUEST_DRAW_REFUSED phase=image_atomic_format format=R32_UINT\n");
				}
				continue;
			}
			const bool shape=i<resources.images.size() && GuestPixelDrawWriteImageShape(i,resources.images[i]);
			if (i<resources.images.size()) print(name,"image",i,resources.images[i]);
			std::fprintf(stderr,"GUEST_DRAW_IMAGE_WRITE_REFUSAL submit=%llx stage=%s index=%zu shape=%u aliased_passes=%x class=%u binding=%u read=%u atomic=%u atomic64=%u heap=%u numeric=%u dimension=%u mip_mode=%u r128=%u\n",
			             static_cast<unsigned long long>(submit_id),name,i,unsigned(shape),unsigned(state.aliased_passes),
			             unsigned(image.resource_class),image.descriptor_index,unsigned(image.read),unsigned(image.atomic),
			             unsigned(image.atomic64),unsigned(image.heap),unsigned(image.numeric_class),unsigned(image.dimension),
			             unsigned(image.mip_mode),unsigned(image.r128));
			std::fflush(stderr);
			EXIT("GUEST_DRAW_REFUSED phase=resource_writes stage=%s image=%zu\n",name,i);
		}
		const bool pixel_gds_append = pixel && !state.aliased_passes && program.info.UsesOnlyGdsAppend() &&
		                              m_context.GetBufferCache().GetGdsBuffer()->IsCoherent();
		stages[stage_count++]={&program.info,&resources,pixel_gds_append,pixel};
	};
	for (const auto& vertex:state.VertexStages()) add_stage("vs",vertex.stage,false);
	if (state.ps_active) add_stage("ps",state.ps_input_info.stage,true);
	// The merged, clamped vertex ranges that AcquireVertexBuffers obtains.
	const auto& vs=state.vertex_info[0];
	std::array<GuestRange,ShaderVertexInputInfo::RES_MAX+1> fetch{};
	size_t fetch_count=0;
	for (int i=0;i<vs.buffers_num && i<ShaderVertexInputInfo::RES_MAX;++i) {
		const auto size=VertexBufferDescriptorSize(i,vs);
		if (!size) continue;
		const auto address=vs.buffers[i].addr;
		if (!address || size>UINT64_MAX-address) EXIT("GUEST_DRAW_REFUSED phase=vertex_range binding=%d address=%llx size=%llx\n",i,static_cast<unsigned long long>(address),static_cast<unsigned long long>(size));
		fetch[fetch_count++]={address,size};
	}
	std::sort(fetch.begin(),fetch.begin()+fetch_count,[](const GuestRange& a,const GuestRange& b) { return a.address<b.address; });
	size_t merged=0;
	for (size_t i=0;i<fetch_count;++i) {
		if (merged && fetch[merged-1].End()>=fetch[i].address) { fetch[merged-1].size=std::max(fetch[merged-1].End(),fetch[i].End())-fetch[merged-1].address; continue; }
		fetch[merged++]=fetch[i];
	}
	fetch_count=merged;
	for (size_t i=0;i<fetch_count;++i) fetch[i].size=ClampRangeSize(fetch[i].address,fetch[i].size);
	// The indices stay a separate request after the vertex ranges: the batch unites overlaps, the alias check below does not see them.
	if (index.size) fetch[fetch_count]=index;
	const size_t fixed_count=fetch_count+(index.size ? 1 : 0);
	// An uncompressed Z plane, or one with expanded HTile captured for this draw, can share its
	// read-only attachment image. PrepareGuestResourceBatch checks the target lease's GPU_READ right.
	m_guest_depth_sampled_image={}; m_guest_depth_sampled_info={}; m_guest_depth_sampled_read.reset();
	if (state.depth_info.image_id && m_guest_draw_resources) {
		auto depth=state.depth_info;
		const auto& info=depth.desc.info;
		const auto& view=depth.desc.view_info;
		depth.load_clear_aspects=DepthLoadClearAspects(depth,false);
		const bool expanded_htile=!m_guest_htile.Empty() && m_guest_htile_depth==info.data.address &&
		                          m_guest_htile_slice==view.base_layer && !m_guest_htile_clear;
		if (depth.CanSampleGuestAttachment(expanded_htile)) {
			m_guest_depth_sampled_image=depth.image_id; m_guest_depth_sampled_info=info;
		}
	}
	std::shared_ptr<DirectGpuResourceBatch> owner;
	GpuCodeRefusal refusal{};
	DirectCpuStatus status;
	{ GpuCodeRefusalScope scope(refusal);status=PrepareGuestResourceBatch(std::span(stages).first(stage_count),std::span(fetch).first(fixed_count),owner,writes,true,index.size!=0); }
	if (status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) {
		const bool texture_lock=refusal.site && std::string_view(refusal.site)=="compute.scope.texture_lock";
		if (!texture_lock || BeginGuestDrawPreparation(submit_id)!=std::chrono::steady_clock::time_point{}) {
			RecordGuestDrawSuspension("resource_batch",status,refusal.site);
			static std::atomic_flag logged=ATOMIC_FLAG_INIT;
			if (texture_lock && !logged.test_and_set(std::memory_order_relaxed)) std::fprintf(stderr,"GUEST_DRAW_RESOURCE_RETRY submit=%llx site=%s address=%llx size=%llx\n",static_cast<unsigned long long>(submit_id),refusal.site,static_cast<unsigned long long>(refusal.details[0]),static_cast<unsigned long long>(refusal.details[1]));
			return status;
		}
		status=DirectCpuStatus::CoherenceUnavailable;
	}
	if (status!=DirectCpuStatus::Ready) {
		for (size_t s=0;s<stage_count;++s) {
			const char* name=s+1==stage_count && state.ps_active ? "ps" : "vs";
			for (size_t i=0;i<stages[s].resources->buffers.size();++i) print(name,"buffer",i,stages[s].resources->buffers[i]);
			for (size_t i=0;i<stages[s].resources->images.size();++i) print(name,"image",i,stages[s].resources->images[i]);
		}
		std::fflush(stderr);
		std::fprintf(stderr,"GUEST_RESOURCE_REFUSAL fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",refusal.fields ? refusal.fields : "absent",(unsigned long long)refusal.details[0],(unsigned long long)refusal.details[1],(unsigned long long)refusal.details[2],(unsigned long long)refusal.details[3],(unsigned long long)refusal.details[4],(unsigned long long)refusal.details[5],(unsigned long long)refusal.details[6],(unsigned long long)refusal.details[7],(unsigned long long)refusal.details[8],(unsigned long long)refusal.details[9]);
		const auto& plane=state.depth_info.desc.info.data;
		if (refusal.site && std::string_view(refusal.site)=="gpu_resource.live_lease" &&
		    plane.address==refusal.details[5] && plane.size==refusal.details[6]) {
			auto depth=state.depth_info;
			const auto& view=depth.desc.view_info;
			const auto& metadata=depth.desc.info.metadata;
			const bool meta_clear=metadata.kind==ImageMetadataKind::Htile &&
			    m_context.GetTextureCache().IsMetaCleared(metadata.range.address,view.base_layer);
			depth.load_clear_aspects=DepthLoadClearAspects(depth,meta_clear);
			std::fprintf(stderr,"GUEST_DRAW_DEPTH_RESOURCE_REFUSAL submit=%llx address=%llx size=%llx write_aspects=%x load_clear=%x z_test=%u z_write=%u z_clear=%u htile=%u htile_clear=%u stencil=%u view_format=%u width=%u height=%u samples=%u base_layer=%u layer_count=%u base_level=%u level_count=%u\n",
			             static_cast<unsigned long long>(submit_id),static_cast<unsigned long long>(plane.address),static_cast<unsigned long long>(plane.size),
			             static_cast<unsigned>(static_cast<vk::ImageAspectFlags::MaskType>(depth.AttachmentWriteAspects())),
			             static_cast<unsigned>(static_cast<vk::ImageAspectFlags::MaskType>(depth.load_clear_aspects)),
			             unsigned(depth.depth_test_enable),unsigned(depth.depth_write_enable),unsigned(depth.depth_clear_enable),
			             unsigned(!m_guest_htile.Empty()),unsigned(depth.guest_htile_clear),unsigned(depth.desc.info.HasStencil()),
			             unsigned(view.format),unsigned(depth.desc.info.extent.width),unsigned(depth.desc.info.extent.height),
			             unsigned(depth.desc.info.samples),unsigned(view.base_layer),unsigned(view.layer_count),unsigned(view.base_level),unsigned(view.level_count));
		}
		EXIT("GUEST_DRAW_REFUSED phase=resources status=%u site=%s writes=%zu fetch=%zu submit=%llx\n",unsigned(status),refusal.site ? refusal.site : "absent",writes.size(),fetch_count,(unsigned long long)submit_id);
	}
	if (!owner) return DirectCpuStatus::Ready;
	// AcquireVertexBuffers binds the raw guest address; an aliased view would bypass the batch anchor.
	for (size_t i=0;i<fetch_count;++i) if (!owner->StagesPm4Read(fetch[i].address,fetch[i].size) && owner->CanonicalAddress(fetch[i].address,fetch[i].size)!=fetch[i].address) EXIT("GUEST_DRAW_REFUSED phase=vertex_alias address=%llx size=%llx\n",static_cast<unsigned long long>(fetch[i].address),static_cast<unsigned long long>(fetch[i].size));
	if (!m_guest_draw_resources) EXIT("GUEST_DRAW_REFUSED phase=resource_targets_missing\n");
	const auto& targets=*m_guest_draw_resources;
	for (const auto& held:owner->Leases()) for (const auto& target:targets) {
		const bool guest=held.GuestAddress()<target.GuestAddress()+target.Width() && target.GuestAddress()<held.GuestAddress()+held.Width();
		const bool storage=held.StorageAddress()<target.StorageAddress()+target.StorageSize() && target.StorageAddress()<held.StorageAddress()+held.StorageSize();
		if (guest || storage) EXIT("GUEST_DRAW_REFUSED phase=resource_target_alias resource=%llx+%llx target=%llx+%llx\n",static_cast<unsigned long long>(held.GuestAddress()),static_cast<unsigned long long>(held.Width()),static_cast<unsigned long long>(target.GuestAddress()),static_cast<unsigned long long>(target.Width()));
	}
	// Load the targets now: inside the scope a target refresh could not widen the buffer cache.
	auto& cache=m_context.GetTextureCache();
	const auto draw_upload_tick=[&]() -> uint64_t {
		if (!RenderContext::ReuseGuestDrawScopeRetirement() || state.color_count!=1 || state.depth_info.image_id ||
		    targets.size()!=1 || !writes.empty() || !m_guest_htile.Empty() || !m_guest_clears ||
		    std::ranges::any_of(*m_guest_clears,&GuestCmaskClear::ready) || m_context.HasRetainedGuestImages() ||
		    m_context.GetBufferCache().HasAsyncReadbacks() || GpuCapture::Recording() ||
		    std::ranges::any_of(std::span(stages).first(stage_count),[](const auto& stage) { return stage.info->uses_dma || stage.info->uses_gds || stage.info->uses_image_heap; })) return 0;
		const auto& color=state.color_info[0];
		const auto& target=targets.front();
		if (!color.image_id || color.desc.info.HasMetadata() || color.desc.info.samples!=1 ||
		    color.desc.info.data!=GuestRange{target.GuestAddress(),target.Width()}) return 0;
		{
			std::scoped_lock cache_lock(cache.m_lock);
			const auto* image=cache.m_slot_images.try_get(color.image_id);
			if (!image || image->info.data!=color.desc.info.data || image->info.HasMetadata() || image->info.IsDepth() || image->info.samples!=1) return 0;
		}
		auto& scheduler=m_context.GetCommandScheduler();
		return scheduler.TryReuseRetiredSharedQueue() ? scheduler.CurrentTick() : 0;
	}();
	for (uint32_t i=0;i<state.color_count;++i) if (state.color_info[i].image_id) (void)cache.FindRenderTarget(state.color_info[i].image_id,state.color_info[i].desc);
	if (state.depth_info.image_id) {
		(void)cache.FindDepthTarget(state.depth_info.image_id,state.depth_info.desc);
	}
	m_context.SetGuestDrawTargets(&targets);
	refusal={};
	{ GpuCodeRefusalScope scope(refusal);status=m_context.BeginGuestComputeResources(owner,true,{},{},false,draw_upload_tick); }
	if (status!=DirectCpuStatus::Ready) {
		m_context.SetGuestDrawTargets(nullptr);
		const auto& details=refusal.details;
		if (status==DirectCpuStatus::RetryAuthority) {
			if (BeginGuestDrawPreparation(submit_id)!=std::chrono::steady_clock::time_point{}) {
				RecordGuestDrawSuspension("resource_scope",status,refusal.site);
				static std::atomic_flag logged=ATOMIC_FLAG_INIT;
				if (!logged.test_and_set(std::memory_order_relaxed)) std::fprintf(stderr,"GUEST_DRAW_SCOPE_RETRY submit=%llx site=%s address=%llx size=%llx\n",static_cast<unsigned long long>(submit_id),refusal.site ? refusal.site : "absent",static_cast<unsigned long long>(details[0]),static_cast<unsigned long long>(details[1]));
				return status;
			}
			status=DirectCpuStatus::CoherenceUnavailable;
		}
		EXIT("GUEST_DRAW_REFUSED phase=resource_scope status=%u site=%s fields=%s values=%llx,%llx,%llx,%llx\n",
		     unsigned(status),refusal.site ? refusal.site : "absent",refusal.fields ? refusal.fields : "none",
		     static_cast<unsigned long long>(details[0]),static_cast<unsigned long long>(details[1]),
		     static_cast<unsigned long long>(details[2]),static_cast<unsigned long long>(details[3]));
	}
	// Covering anchors first, as the compute scope does.
	std::vector<GuestRange> cache_ranges;
	cache_ranges.reserve(owner->Requests().size());
	for (size_t r=0;r<owner->Requests().size();++r) {
		const auto& request=owner->Requests()[r];
		// The index stream, sampled DCC keys and staged PM4 neighbor are copied from backing.
		if ((index.size && r==fetch_count) || request.ExactFootprint()) continue;
		const auto canonical=owner->CanonicalAddress(request.address,request.size);
		if (!canonical) EXIT("GUEST_DRAW_REFUSED phase=resource_canonical address=%llx\n",static_cast<unsigned long long>(request.address));
		cache_ranges.push_back({canonical,request.size});
	}
	std::stable_sort(cache_ranges.begin(),cache_ranges.end(),[](const auto& a,const auto& b) { return a.size>b.size; });
	for (const auto& range:cache_ranges) if (!m_context.GetBufferCache().CanReadMemoryExact(range.address,range.size)) (void)m_context.GetBufferCache().FindBuffer(range.address,range.size);
	return DirectCpuStatus::Ready;
}
const char* GuestDrawDepthReason(const HW::Context& context) noexcept {
    const auto& dc=context.GetDepthControl(); const auto& rc=context.GetRenderControl();
    // Copies are refused before the depth target's early returns can skip them.
    if (rc.copy_depth_to_color || rc.copy_stencil_to_color) return "depth_copy";
    if ((context.GetColorControl().mode==2 || context.GetColorControl().mode==6) && (dc.z_enable || dc.z_write_enable || dc.stencil_enable || dc.depth_bounds_enable || rc.depth_clear_enable || rc.stencil_clear_enable)) return "depth_domain";
    return nullptr;
}
const char* GuestIndexRangeReason(uint64_t address,uint32_t count,uint32_t index_type) noexcept {
    if (index_type>2) return "index_type";
    const uint64_t element=index_type==0 ? 2 : index_type==1 ? 4 : 1;
    // The host copy: 8-bit indices widen to 16 bits; one batch request bounds both.
    const uint64_t size=uint64_t(count)*element,host=uint64_t(count)*(element==1 ? 2 : element);
    // AgcDcbDrawIndex only needs an even address; the copy is byte-wise into an aligned host stream.
    if (!address || address%(element==1 ? 1 : 2)) return "index_align";
    if (!count || host>LibKernel::Memory::DirectGpuDrawSpanLimit || !Common::GuestMemory::Valid(address,size)) return "index_range";
    return nullptr;
}
bool GuestMeshSinglePointIndexSupported(const DrawIndexArgs& args) noexcept {
    return args.index_count==1 && args.index_type_and_size==0 &&
           args.base_vertex==0 && args.first_instance==0 && args.offset_source==DrawOffsetSource::IndirectArgs;
}
const char* GuestEliminateFastClearReason(const HW::Context& context,const DrawAutoArgs& args) noexcept {
    if (context.GetColorControl().mode!=2) return "metadata-mode";
    if (args.vertex_count!=3 || args.instance_count!=1 || args.first_vertex || args.first_instance || args.offset_source!=DrawOffsetSource::DrawState) return "metadata-shape";
    bool selected=false;
    for (uint32_t slot=0;slot<RENDER_COLOR_ATTACHMENTS_MAX;++slot) {
        if (!render_target_mask_slot(context.GetRenderTargetMask(),slot)) continue;
        selected=true; const auto& rt=context.GetRenderTarget(slot);
        if (!rt.base.addr || !Common::GuestMemory::Valid(rt.base.addr,1)) return "metadata-target";
        if (rt.info.dcc_compression_enable || rt.info.fmask_compression_enable || rt.info.fmask_data_compression_disable || rt.info.fmask_one_frag_mode || rt.dcc_addr.addr || (rt.info.cmask_fast_clear_enable ? !rt.cmask.addr : rt.cmask.addr!=0) || rt.dcc.data_write_on_dcc_clear_to_reg || rt.dcc.dcc_clear_key_enable || rt.dcc.color_transform || rt.attrib3.write_vrs_rate_hint_to_cmask) return "metadata-backing-required";
        if (rt.attrib.num_samples || rt.attrib.num_fragments) return "metadata-msaa";
        if (rt.attrib3.dimension>2) return "metadata-dimension";
    }
    return selected ? nullptr : "metadata-no-target";
}


// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::GuestDraw(uint64_t submit_id,CommandBuffer& buffer,const DrawIndexArgs* index_args,const DrawAutoArgs* auto_args,std::shared_ptr<GpuCodeSelection>* selection) {
	return GuestDrawRoute(submit_id,buffer,index_args,auto_args,selection);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::GuestDrawRoute(uint64_t submit_id,CommandBuffer& buffer,const DrawIndexArgs* index_args,const DrawAutoArgs* auto_args,std::shared_ptr<GpuCodeSelection>* selection) {
	{
		if (index_args ? index_args->indirect.address : auto_args->indirect.address) EXIT("GUEST_DRAW_REFUSED phase=indirect-domain\n");
		if (index_args ? !index_args->index_count || !index_args->instance_count : !auto_args->vertex_count || !auto_args->instance_count) return true;
		if (index_args) if (const auto* why=GuestIndexRangeReason(reinterpret_cast<uint64_t>(index_args->index_addr),index_args->index_count,index_args->index_type_and_size)) EXIT("GUEST_DRAW_REFUSED phase=%s address=%llx count=%u type=%u\n",why,static_cast<unsigned long long>(reinterpret_cast<uint64_t>(index_args->index_addr)),index_args->index_count,index_args->index_type_and_size);
        std::vector<LibKernel::Memory::DirectCpuLease> targets;
        std::array<GuestCmaskClear,RENDER_COLOR_ATTACHMENTS_MAX> clears;
        EXIT_IF(m_guest_draw_resources || m_guest_clears);
        m_guest_draw_resources=&targets; m_guest_clears=&clears; m_guest_draw_emitted=false; m_guest_depth_unwritten=0;
        m_guest_stencil_unwritten=0; m_guest_htile={}; m_guest_htile_depth=0; m_guest_htile_slice=0; m_guest_htile_clear=false;
        m_guest_depth_sampled_image={}; m_guest_depth_sampled_info={}; m_guest_depth_sampled_read.reset();
        const auto finish=[this](void*) { FinishGuestDrawResources(); m_context.SetGuestDrawAttachmentSnapshots({}); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; m_guest_depth_sampled_image={}; m_guest_depth_sampled_info={}; m_guest_depth_sampled_read.reset(); };
        std::unique_ptr<void,decltype(finish)> resources(this,finish);
        const auto& regs=buffer.GetRegisters();
        // Native ConsumeMetadataColorOperation: FCE (2) and DCC decompress (6) expand the targets' clears without a draw,
        // which the metadata plans below materialize and publish; FMASK decompress (5) only skips the draw.
        const auto mode=regs.GetColorControl().mode;
        const bool metadata=mode==2 || mode==6;
        if (static std::atomic<uint32_t> printed{0};mode!=1 && mode!=2 && printed.load(std::memory_order_relaxed)<8 && printed.fetch_add(1)<8) std::fprintf(stderr,"GUEST_DRAW_COLOR_MODE mode=%u op=%02x target_mask=%08x indexed=%u\n",unsigned(mode),unsigned(regs.GetColorControl().op),regs.GetRenderTargetMask(),unsigned(index_args!=nullptr));
        if (mode==5) {
            for (uint32_t slot=0;slot<RENDER_COLOR_ATTACHMENTS_MAX;++slot) if (const auto& rt=regs.GetRenderTarget(slot);render_target_mask_slot(regs.GetRenderTargetMask(),slot) && rt.base.addr && (rt.info.fmask_compression_enable || rt.info.fmask_data_compression_disable || rt.attrib.num_samples || rt.attrib.num_fragments)) EXIT("GUEST_DRAW_REFUSED phase=color_mode_fmask slot=%u\n",slot);
            ResetBindings(); return true;
        }
        // Mode 0 (Disable) draws through the normal path with no color target (ResolveRenderColorTarget).
        if (mode!=0 && mode!=1 && !metadata) EXIT("GUEST_DRAW_REFUSED phase=color_mode mode=%u op=%02x target_mask=%08x\n",unsigned(mode),unsigned(regs.GetColorControl().op),regs.GetRenderTargetMask());
        // Metadata draws are the 3-vertex auto clears only; an indexed one is refused here.
        if (metadata && (index_args || auto_args->vertex_count!=3 || auto_args->instance_count!=1 || auto_args->first_vertex || auto_args->first_instance || auto_args->offset_source!=DrawOffsetSource::DrawState)) EXIT("GUEST_DRAW_REFUSED phase=metadata_shape\n");
        if (const auto* why=GuestDrawDepthReason(regs)) EXIT("GUEST_DRAW_REFUSED phase=%s\n",why);
        if (metadata) {
            for (uint32_t slot=0;slot<RENDER_COLOR_ATTACHMENTS_MAX;++slot) if (render_target_mask_slot(regs.GetRenderTargetMask(),slot)) {
                RenderColorInfo target{};
                if (!ResolveRenderColorTarget(buffer,target,slot,false,false,nullptr,true)) {
                    resources.release(); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; return false;
                }
            }
            if (targets.empty()) EXIT("GUEST_DRAW_REFUSED phase=metadata_no_target\n");
            for (const auto& plan:clears) if (plan.ready && !TextureCache::GuestCmaskClearCurrent(plan)) EXIT("GUEST_DRAW_REFUSED phase=metadata_changed\n");
            for (uint32_t slot=0;slot<RENDER_COLOR_ATTACHMENTS_MAX;++slot) if (render_target_mask_slot(regs.GetRenderTargetMask(),slot)) {
                // Nothing to expand (no metadata, or keys and CMASK already 0xff): the target is neither written nor published.
                const auto& plan=clears[slot];
                if (!plan.ready || (plan.bytes.front()==0xff && (plan.auxiliary_bytes.empty() || plan.auxiliary_bytes.front()==0xff))) continue;
                RenderColorInfo target{};
                ResolveRenderColorTarget(buffer,target,slot);
                if (!target.image_id) EXIT("GUEST_DRAW_REFUSED phase=metadata_target\n");
                (void)m_context.GetTextureCache().FindRenderTarget(target.image_id,target.desc);
            }
            m_guest_draw_emitted=true; ResetBindings(); return true;
        }
		const auto& shaders=buffer.GetShaders();
		const auto& context=buffer.GetRegisters();
		using Prospero::ShaderBinaryType;
		const auto& vs=shaders.GetVs();
		const bool merged=(context.GetShaderStages()&0x20u)!=0;
		const auto primitive=buffer.GetUserConfig().GetPrimType();
		const auto ps=shaders.GetPs().ps_regs.data_addr;
		const bool unsupported_mesh_index=index_args &&
		    (!GuestMeshSinglePointIndexSupported(*index_args) || (context.GetShaderStages() & (3u << 19u)));
		if (primitive==Prospero::PrimitiveType::kPatch || (!merged && vs.gs_regs.rsrc2.lds_size) ||
		    (merged && (unsupported_mesh_index || primitive!=Prospero::PrimitiveType::kPointList || !vs.gs_regs.rsrc2.lds_size || !ps))) {
			EXIT("GUEST_DRAW_REFUSED phase=stage-domain stages=%x gs_lds=%u primitive=%u restart=%x es=%llx gs=%llx gs_userdata=%llx ps=%llx indexed=%u indices=%u type=%u address=%llx instances=%u base_vertex=%d first_instance=%u\n",
			     unsigned(context.GetShaderStages()),unsigned(vs.gs_regs.rsrc2.lds_size),unsigned(primitive),
			     unsigned(buffer.GetUserConfig().GetPrimitiveResetControl()),
			     static_cast<unsigned long long>(vs.es_regs.data_addr),static_cast<unsigned long long>(vs.gs_regs.data_addr),
			     static_cast<unsigned long long>(vs.gs_regs.user_data_addr),static_cast<unsigned long long>(ps),
			     unsigned(index_args!=nullptr),index_args ? index_args->index_count : 0u,
			     index_args ? index_args->index_type_and_size : 0u,
			     index_args ? reinterpret_cast<unsigned long long>(index_args->index_addr) : 0ull,
			     index_args ? index_args->instance_count : 0u,index_args ? index_args->base_vertex : 0,
			     index_args ? index_args->first_instance : 0u);
		}
		if (merged && !m_context.GetGraphics().mesh_shader_enabled) EXIT("GUEST_DRAW_REFUSED phase=mesh-feature\n");
		const std::array<uint64_t,3> addresses{vs.es_regs.data_addr,ps,vs.gs_regs.data_addr};
		const size_t count=merged ? 3 : ps ? 2 : 1;
		std::array<std::shared_ptr<const ComputeCodeSnapshot>,3> snapshots;
		std::shared_ptr<GpuCodeSelection> local_selection;
		auto& pending=selection ? *selection : local_selection;
		auto deadline=std::chrono::steady_clock::time_point::max();
		GpuCodeRequest request;
		const auto open_request=[&] {
			LibKernel::Memory::GpuCodeRefusal request_refusal{};
			LibKernel::Memory::DirectCpuStatus request_status;
			{
				LibKernel::Memory::GpuCodeRefusalScope scope(request_refusal);
				LibKernel::Memory::GpuCodeRefusalInvocation invocation;
				request_status=PrepareGuestDrawCodeRequest(submit_id,request,deadline);
			}
			if(request_status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=code-request status=%u reason=%s\n",unsigned(request_status),request_refusal.literal ? request_refusal.literal : "absent");
		};
		if(selection) open_request();
		// SnapshotGpuCodeSet claims its own refusal record, separate from request preparation.
		LibKernel::Memory::GpuCodeRefusal capture_refusal{};LibKernel::Memory::GpuCodeRefusalScope capture_scope(capture_refusal);
		const auto status=SnapshotGpuCodeSet(std::span(addresses).first(count),std::span(snapshots).first(count),pending,LibKernel::Memory::GpuCodeRoute::DirectOnly,request,deadline,{},selection!=nullptr);
		if (status==LibKernel::Memory::DirectCpuStatus::RetryAuthority ||
		    (status==LibKernel::Memory::DirectCpuStatus::RetryMutation && request.Valid() && request.IsDraw())) {
			RecordGuestDrawSuspension("code_capture",status,capture_refusal.site);
			resources.release(); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; return false;
		}
		if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=code-capture status=%u vs=%llx ps=%llx color_mode=%u site=%s fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx\n",unsigned(status),(unsigned long long)addresses[0],(unsigned long long)addresses[1],unsigned(context.GetColorControl().mode),capture_refusal.site ? capture_refusal.site : "absent",capture_refusal.fields ? capture_refusal.fields : "absent",(unsigned long long)capture_refusal.details[0],(unsigned long long)capture_refusal.details[1],(unsigned long long)capture_refusal.details[2],(unsigned long long)capture_refusal.details[3],(unsigned long long)capture_refusal.details[4],(unsigned long long)capture_refusal.details[5]);
		if(request.IsDraw()) FinishGuestDrawCodeCapture(submit_id);
		const char* code_reason=GraphicsCodeMetadataReason(snapshots[0]->metadata,snapshots[2] ? ShaderBinaryType::kGsFront : ShaderBinaryType::kGs);
		if (!code_reason && ps) code_reason=GraphicsCodeMetadataReason(snapshots[1]->metadata,ShaderBinaryType::kPs);
		if (!code_reason && snapshots[2]) code_reason=GraphicsCodeMetadataReason(snapshots[2]->metadata,ShaderBinaryType::kGsBack);
		if (code_reason) {
			PrintGuestDrawCodeMetadata("vs",*snapshots[0]);
			if (ps) PrintGuestDrawCodeMetadata("ps",*snapshots[1]);
			if (snapshots[2]) {
				const auto& back=*snapshots[2];
				PrintGuestDrawCodeMetadata("gs",back);
				const auto* users=back.metadata.user_data;
				constexpr auto slot=uint32_t(DirectResourceType::PtrExtendedUserData);
				if (users && users->eud_size_dw && users->direct_resource_offset && users->direct_resource_count>slot) {
					std::fprintf(stderr,"GUEST_DRAW_GS_EUD s0s1=%llx slot_sgpr=%u front_user_sgprs=%u hash=%llx prefix=",
					             static_cast<unsigned long long>(vs.gs_regs.user_data_addr),unsigned(users->direct_resource_offset[slot]),
					             unsigned(vs.gs_regs.rsrc2.user_sgpr),static_cast<unsigned long long>(back.hash));
					for (const auto word:std::span(back.code).first(std::min<size_t>(32,back.code.size()))) std::fprintf(stderr,"%08x,",word);
					std::fputc('\n',stderr);
				}
			}
			std::fflush(stderr);
			EXIT("GUEST_DRAW_REFUSED phase=resource-domain reason=%s\n",code_reason);
		}
		// The vertex tables may be GPU-only: read them here, where GPU authority can be taken.
		auto vertex_tables=ShaderPrefetchGuestVertexTablesGuest(shaders.GetVs(),context,snapshots[0],request);
		if (vertex_tables!=LibKernel::Memory::DirectCpuStatus::Ready) {
			resources.release(); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; return false;
		}
		const auto clear_tables=[](void*) { ShaderClearGuestVertexTables(); };
		std::unique_ptr<void,decltype(clear_tables)> tables_scope(this,clear_tables);
		// A GPU-only SRT stops a stage's walk under the context lock: replay it here, then retry the draw.
		const auto clear_srt=[](void*) { ClearFrozenGuestSrt(); ResetDeferredBodyGeneration(); };
		std::unique_ptr<void,decltype(clear_srt)> srt_scope(this,clear_srt);
		const GraphicsCodeSnapshots guest_code{snapshots[0],snapshots[1],snapshots[2]};
		for (;;) {
			{
				for (uint32_t slot=0;slot<RENDER_COLOR_ATTACHMENTS_MAX;++slot) if (render_target_mask_slot(regs.GetRenderTargetMask(),slot)) {
					RenderColorInfo target{};
					if (!ResolveRenderColorTarget(buffer,target,slot,false,false,nullptr,true)) {
						resources.release(); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; return false;
					}
				}
				if (RenderDepthInfo depth{}; !ResolveRenderDepthTarget(buffer,depth,nullptr,true)) {
					resources.release(); m_guest_draw_resources=nullptr; m_guest_clears=nullptr; return false;
				}
			}
			// A draw may look up several variants of its programs (sample count, merged targets, layer window), each with
			// its own plan. Every plan is replayed once, so the loop ends with the draw's last variant.
			std::vector<const ShaderRecompiler::IR::ResourcePlan*> replayed;
			for (;;) {
				DrawRenderState state{};
				state.guest_code=&guest_code;
				if (!GetDrawTopology(buffer.GetUserConfig(),state.topology)) EXIT("GUEST_DRAW_REFUSED phase=topology\n");
				// The caches refuse out-of-batch effects by exception; stop before the finisher publishes.
				try {
					ResetDeferredBodyGeneration();
					const bool drawn=index_args ? DrawIndexBody(submit_id,buffer,*index_args,&state,nullptr,DrawPrepared::No) : DrawAutoBody(submit_id,buffer,*auto_args,&state,nullptr,DrawPrepared::No);
					// Bit 64 Serve: a seal that missed a lock in its generation try is proven here, past the context lock. A draw not
					// recorded has nothing to prove; a recorded one cannot be taken back, so an unproven one stops.
					if (m_guest_draw_emitted && !VerifyDeferredBodyGeneration()) {
						unsigned late_status=0;
						const char* late_site=DeferredBodyGenerationLate(&late_status);
						EXIT("GUEST_DRAW_REFUSED phase=srt_body_generation_late status=%u site=%s\n",late_status,late_site);
					}
					ResetDeferredBodyGeneration();
					return drawn;
				}
				catch (const GuestSrtReplay& replay) {
					// A stage already replayed that still reads outside its frozen copy is refused.
					if (std::find(replayed.begin(),replayed.end(),replay.plan)!=replayed.end()) EXIT("GUEST_DRAW_REFUSED phase=srt_materialize hash=%016llx address=%llx dwords=%u status=%u reads=%zu user_data=%zu route=gpu\n",static_cast<unsigned long long>(replay.hash),static_cast<unsigned long long>(replay.address),replay.dwords,replay.status,replay.plan->srt_reads.size(),replay.user_data.size());
					replayed.push_back(replay.plan);
					const bool pm4=request.IsDraw();
					const auto srt_deadline=pm4 ? BeginGuestDrawPreparation(submit_id) : std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;
					bool replayed_srt=false;
					replayed_srt=ReplayGuestSrt(replay,srt_deadline,pm4);
					if (!replayed_srt) {
						EXIT_IF(m_guest_draw_emitted);
						ResetBindings();
						return false;
					}
					continue;
				}
				catch (const std::exception& exception) { EXIT("GUEST_DRAW_REFUSED phase=resource_scope_exception what=%s\n",exception.what()); }
				catch (...) { EXIT("GUEST_DRAW_REFUSED phase=resource_scope_exception what=unknown\n"); }
				break;
			}
			EXIT_IF(m_guest_draw_emitted || !targets.empty());
		}
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::DrawAuto(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args,std::shared_ptr<GpuCodeSelection>* selection) {
	EXIT_NOT_IMPLEMENTED(buffer.GetUserConfig().HasUnsupportedStereoDrawState());
	if (Common::GuestMemory::base!=0) return GuestDraw(submit_id,buffer,nullptr,&args,selection);
	CpSplitProf::ItemScope split_item(CpSplitProf::ItemKind::Draw);
	if (CpPipeline::FrontActive() && PipelineDraw(buffer, nullptr, &args)) {
		return true;
	}
	return RunArgsFallback([&] { return DrawAutoBody(submit_id, buffer, args, nullptr, nullptr, DrawPrepared::No); });
}

// Counts each body run by its result (PERF entries); false suspends the PM4 slice on the biased route.
bool RenderExecutor::DrawAutoBody(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args, DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage) {
	const bool drawn=DrawAutoBodyImpl(submit_id,buffer,args,prepared,record,stage);
	PerfStats::Add(drawn ? PerfStats::Counter::DrawBodyTrue : PerfStats::Counter::DrawBodyFalse,1);
	return drawn;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::DrawAutoBodyImpl(uint64_t submit_id, CommandBuffer& buffer,
                                  const DrawAutoArgs& args, DrawRenderState* prepared,
                                  CpPipeline::DrawRecord* record, DrawPrepared stage) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer perf_timer(PerfStats::Counter::DrawNs, PerfStats::Counter::DrawCount);
	PerfStats::NoteWork();

	EXIT_IF(buffer.IsInvalid());
	EXIT_IF(args.offset_source == DrawOffsetSource::DrawState && args.first_instance != 0);
	m_context.GetCommandScheduler().StartOperation();
	auto& ucfg   = buffer.GetUserConfig();
	auto& sh_ctx = buffer.GetShaders();

	RenderContextLock lock(m_context.GetMutex());
	if (args.indirect.address == 0 && (args.vertex_count == 0 || args.instance_count == 0)) {
		return true;
	}

	if (prepared == nullptr) {
		if (ConsumeMetadataColorOperation(buffer) ||
		    DepthStencilCopy(buffer) ||
		    ResolveColorTargets(buffer)) {
			ResetBindings();
			return true;
		}

		if (!DrawHasValidVertexShader(sh_ctx)) {
			return true;
		}
	}

	if (graphics_debug_dump_enabled()) {
		LOGF("GraphicsRenderDrawIndexAuto():Shader:\n");
		uc_print("GraphicsRenderDrawIndexAuto():UserConfig:", ucfg);
		hw_print(buffer);

		LOGF("GraphicsRenderDrawIndexAuto():Parameters:\n"
		     "\t vertex_count        = 0x%08" PRIx32 "\n"
		     "\t instance_count      = 0x%08" PRIx32 "\n"
		     "\t first_vertex        = 0x%08" PRIx32 "\n"
		     "\t first_instance      = 0x%08" PRIx32 "\n",
		     args.vertex_count, args.instance_count, args.first_vertex, args.first_instance);
	}

	uc_check(ucfg);

	hw_check(buffer);

	const DrawCallInfo draw {false, args.vertex_count, args.instance_count};

	std::optional<DrawRenderState> local_state;
	DrawRenderState&               state = DrawStateOf(prepared, local_state, args.indirect.offsets,
	                                                   MeshIndirectGpuEnabled() ? args.indirect.count : 0);
	if (prepared == nullptr) {
		NotePatchDraw(ucfg);
	}
	if (prepared == nullptr && !GetDrawTopology(ucfg, state.topology)) {
		ResetBindings();
		return true;
	}
	if (!PrepareDrawRenderState(buffer, draw, state, record,
	                            stage)) {
		ResetBindings();
		return true;
	}

	const bool rect_list = Prospero::IsRectList(ucfg.GetPrimType());
	if (rect_list && state.vertex_info[0].buffers_num == 0 &&
	    state.vertex_info[0].stage.program->param_export_mask == 0 &&
	    state.ps_input_info.input_num != 0) {
		if (graphics_debug_dump_enabled()) {
			LOGF("DrawIndexAuto: skipping rect-list draw with no VS param exports and PS inputs: "
			     "ps_inputs=%u ps=0x%016" PRIx64 " es=0x%016" PRIx64 " gs=0x%016" PRIx64 "\n",
			     state.ps_input_info.input_num, sh_ctx.GetPs().ps_regs.data_addr,
			     sh_ctx.GetVs().es_regs.data_addr, sh_ctx.GetVs().gs_regs.data_addr);
		}
		ResetBindings();
		return true;
	}

	// Biased draws: the resource scope covers the bindings and the draw, after the target leases.
	const auto end_scope = [](RenderContext* context) { context->EndGuestComputeResources(); context->SetGuestDrawTargets(nullptr); };
	std::unique_ptr<RenderContext, decltype(end_scope)> guest_scope(nullptr, end_scope);
	std::vector<GuestComputeWrite> guest_writes;
	if (Common::GuestMemory::base != 0) {
		if (BeginGuestDrawResources(submit_id, state, guest_writes) != LibKernel::Memory::DirectCpuStatus::Ready) {
			ResetBindings();
			return false;
		}
		if (m_context.GuestComputeOwner()) guest_scope.reset(&m_context);
	}
	LogDrawStateIfNeeded(buffer, draw, state, 0, nullptr);
	const auto emit = ResolveDrawEmit(ucfg, state.vertex_info, args.offset_source,
	                                  static_cast<int32_t>(args.first_vertex), args.first_instance,
	                                  args.indirect);
	if (emit) {
		ExecutePreparedDraw(buffer, draw, state, *emit, {}, guest_writes);
	}
	ResetBindings();
	if(guest_scope && KeepDrawScopeForReadback(state,guest_writes)) (void)guest_scope.release();
	return emit.has_value();
}

// The register predicate of DepthStencilCopy (a copy draw runs on the GPU thread).
static bool DepthStencilCopyRequested(const HW::Context& hw) {
	const auto& z        = hw.GetDepthRenderTarget();
	const auto& override = hw.GetDepthRenderOverride();
	return (override.force_z_dirty && override.force_z_valid &&
	        z.z_info.format != Prospero::DepthFormat::kInvalid && z.z_read_base_addr != 0 &&
	        z.z_write_base_addr != 0 && z.z_read_base_addr != z.z_write_base_addr) ||
	       (override.force_stencil_dirty && override.force_stencil_valid &&
	        z.stencil_info.format != Prospero::StencilFormat::kInvalid &&
	        z.stencil_read_base_addr != 0 && z.stencil_write_base_addr != 0 &&
	        z.stencil_read_base_addr != z.stencil_write_base_addr);
}

// The program cache rewrites a stage's resource snapshot at its next lookup: the record keeps its own.
// `queued`: the lookup of a draw about to be published (KYTY_QUEUED_READS_SKIP, KYTY_QUEUED_STATE_SWAP);
// otherwise everything is copied.
static void CopySnapshots(CpPipeline::DrawRecord& record, bool queued) {
	const bool skip_reads = queued && CpPipeline::SkipQueuedReads();
	const bool swap       = queued && CpPipeline::SwapQueuedState();
	const auto keep       = [&](ShaderStageRuntime& stage, ShaderRecompiler::IR::ResourceSnapshot& own) {
		if (stage.resources == nullptr || stage.resources == &own) return;
		const auto& from   = *stage.resources;
		uint32_t    traded = 0;
		if (swap) {
			// The program cache's own snapshot (not const there), which only a lookup reads or writes. The stages
			// of a draw never share one: the stage is part of the program key.
			traded = ShaderRecompiler::IR::TradeSnapshot(
			    own, const_cast<ShaderRecompiler::IR::ResourceSnapshot&>(from), !skip_reads);
		} else if (skip_reads) {
			ShaderRecompiler::IR::CopySnapshotWithoutReads(own, from);
		} else {
			own = from;
		}
		if (PerfStats::Enabled()) CpPipeline::NoteSnapshot(from.specialization_reads.size(), !skip_reads, traded);
		stage.resources = &own;
	};
	for (size_t i = 0; i < record.state.vertex_info.size(); i++) {
		keep(record.state.vertex_info[i].stage, record.snapshots[i]);
	}
	keep(record.state.ps_input_info.stage, record.snapshots[3]);
}

static bool DrawWritesMemory(const DrawRenderState& state) {
	return std::ranges::any_of(state.VertexStages(),
	                           [](const auto& vs) { return HasShaderBufferWrites(vs.stage); }) ||
	       (state.ps_active && HasShaderBufferWrites(state.ps_input_info.stage));
}

// KYTY_QUEUE_WRITER_DRAWS: the guest ranges a buffer-writing draw's bindings will mark written, from
// the stage snapshots its lookup captured: the range FindBuffers starts from (it only shrinks it).
// False when a write is not described that way (address writes, DMA, GDS, BDA table, fault buffer,
// unbounded or oversized descriptors): such a draw stays on the GPU thread.
static bool PredictDrawWrites(const DrawRenderState& state, std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	using ShaderRecompiler::IR::DescriptorBindingKind;
	ranges.clear();
	const auto stage_writes = [&](const ShaderStageRuntime& runtime) {
		const auto& program = *runtime.program;
		const auto& counts  = program.bindings.descriptor_counts;
		if (program.has_address_writes || program.info.uses_dma || program.info.uses_gds ||
		    counts[static_cast<size_t>(DescriptorBindingKind::Gds)] != 0 ||
		    counts[static_cast<size_t>(DescriptorBindingKind::BdaPagetable)] != 0 ||
		    counts[static_cast<size_t>(DescriptorBindingKind::FaultBuffer)] != 0) {
			return false;
		}
		const auto& resources = *runtime.resources;
		for (uint32_t i = 0; i < program.info.buffers.size() && i < resources.buffers.size(); i++) {
			const auto& metadata = program.info.buffers[i];
			if (!metadata.written || metadata.descriptor_index == UINT32_MAX) continue;
			ShaderBufferResource descriptor;
			std::memcpy(descriptor.fields, resources.buffers[i].dwords.data(), sizeof(descriptor.fields));
			// Sized against the stages' reads, which a queued record may lack (KYTY_QUEUED_READS_SKIP).
			if (descriptor.NumRecords() == UINT32_MAX) return false;
			const auto address = descriptor.Base48();
			const auto size    = ShaderRecompiler::IR::BufferBindingSize(metadata, descriptor);
			if (address < BufferCache::CACHING_PAGESIZE || size == 0) continue; // binds nothing
			if (size >= (uint64_t {1} << 30u)) return false;                     // clamped to mappings
			ranges.emplace_back(address, size);
		}
		return true;
	};
	for (const auto& vs: state.VertexStages()) {
		if (!stage_writes(vs.stage)) return false;
	}
	return !state.ps_active || stage_writes(state.ps_input_info.stage);
}

// GPU thread: a re-lookup serves a draw that already began its image heap draw.
static bool g_pipeline_relookup = false;

static_assert(std::is_trivially_copyable_v<DrawRenderState>); // filled with 0xa5 and compared bytewise

int DrawStateInPlaceMode() noexcept {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_DRAW_STATE_IN_PLACE");
		const int   m     = value != nullptr && (*value == '0' || *value == '2') ? *value - '0' : 1;
		if (m != 1) std::printf("KYTY_DRAW_STATE_IN_PLACE=%d\n", m);
		return m;
	}();
	// In-session A/B: arm 0 forces the old path (0), arm 1 keeps the default (1).
	return mode == 1 && PerfStats::AbOff("draw_state_in_place") ? 0 : mode;
}

// Not inlined: both modes are one symbol in a CPU profile.
[[gnu::noinline]] void ResetDrawStateForLookup(DrawRenderState& state, vk::PrimitiveTopology topology,
                                               int mode) {
	if (mode == 0) {
		state          = {};
		state.topology = topology;
		return;
	}
	if (mode == 2) std::memset(static_cast<void*>(&state), 0xa5, sizeof(state));
	state.guest_code = nullptr;
	// The lookup rebuilds the pixel stage and the stages it uses (PrepareProgram), the target resolution
	// the color entries it uses; the rest is read before being written.
	std::construct_at(&state.depth_info);    // ResolveRenderDepthTarget may leave it untouched
	std::construct_at(&state.color_info[0]); // the pass sample count reads it without color targets
	state.color_count              = 0;
	state.aliased_passes           = 0;
	state.mrt_mask                 = 0;
	state.topology                 = topology;
	state.primitive_restart_enable = false;
	state.ps_active                = false;
	for (auto& stage: state.vertex_info) {
		std::construct_at(&stage.stage); // VertexStages, CopySnapshots, and a lookup that returns early
	}
	state.indirect_offsets = {};
	state.indirect_count   = 0;
	state.tess_deferred    = false;
}

// Bytes of a DrawRenderState that value-initialization leaves as they were: padding, which nothing reads
// and copies may or may not carry.
static const std::vector<bool>& DrawStatePadding() {
	static const std::vector<bool> mask = [] {
		static DrawRenderState zeros, ones;
		std::memset(static_cast<void*>(&zeros), 0x00, sizeof(zeros));
		std::memset(static_cast<void*>(&ones), 0xff, sizeof(ones));
		std::construct_at(&zeros);
		std::construct_at(&ones);
		const auto*       x = reinterpret_cast<const unsigned char*>(&zeros);
		const auto*       y = reinterpret_cast<const unsigned char*>(&ones);
		std::vector<bool> m(sizeof(DrawRenderState));
		for (size_t i = 0; i < m.size(); i++) m[i] = x[i] != y[i];
		// Also what the stage resets of the lookup (`info = {}`, a copy) leave as they were.
		std::memset(static_cast<void*>(&zeros), 0x00, sizeof(zeros));
		std::memset(static_cast<void*>(&ones), 0xff, sizeof(ones));
		for (auto* s: {&zeros, &ones}) {
			for (auto& stage: s->vertex_info) stage = {};
			s->ps_input_info = {};
		}
		const auto mark = [&](const auto& field) {
			const auto base = static_cast<size_t>(reinterpret_cast<const unsigned char*>(&field) - x);
			for (size_t i = base; i < base + sizeof(field); i++) m[i] = m[i] || x[i] != y[i];
		};
		for (const auto& stage: zeros.vertex_info) mark(stage);
		mark(zeros.ps_input_info);
		return m;
	}();
	return mask;
}

// `field` (of `a`, `size` bytes) against the same bytes of `b`, padding left out; `offset` from the state start.
static bool BytesDiffer(const DrawRenderState& a, const DrawRenderState& b, const void* field, size_t size,
                        size_t& offset) {
	const auto* x    = reinterpret_cast<const unsigned char*>(&a);
	const auto* y    = reinterpret_cast<const unsigned char*>(&b);
	const auto  base = static_cast<size_t>(static_cast<const unsigned char*>(field) - x);
	const auto& pad  = DrawStatePadding();
	for (size_t i = base; i < base + size; i++) {
		if (!pad[i] && x[i] != y[i]) {
			offset = i;
			return true;
		}
	}
	return false;
}

const char* DrawStateLookupDiff(const DrawRenderState& state, const DrawRenderState& reference,
                                size_t& offset) {
	offset = 0;
	if (static_cast<bool>(state.vertex_info[0].stage) != static_cast<bool>(reference.vertex_info[0].stage)) {
		return "vertex_info[0].stage";
	}
	if (!reference.vertex_info[0].stage) return nullptr; // skipped draw
#define KYTY_DRAW_STATE_FIELD(f)          \
	if (state.f != reference.f) return #f
	KYTY_DRAW_STATE_FIELD(tess_deferred);
	KYTY_DRAW_STATE_FIELD(topology);
	KYTY_DRAW_STATE_FIELD(primitive_restart_enable);
	KYTY_DRAW_STATE_FIELD(ps_active);
	KYTY_DRAW_STATE_FIELD(mrt_mask);
	KYTY_DRAW_STATE_FIELD(aliased_passes);
	KYTY_DRAW_STATE_FIELD(color_count);
	KYTY_DRAW_STATE_FIELD(indirect_offsets);
	KYTY_DRAW_STATE_FIELD(indirect_count);
	KYTY_DRAW_STATE_FIELD(VertexStages().size());
#undef KYTY_DRAW_STATE_FIELD
	const auto differs = [&](const auto& field) {
		return BytesDiffer(state, reference, &field, sizeof(field), offset);
	};
	if (differs(state.depth_info)) return "depth_info";
	if (differs(state.color_info[0])) return "color_info[0]";
	if (differs(state.ps_input_info)) return "ps_input_info";
	static constexpr const char* Names[] = {"vertex_info[0]", "vertex_info[1]", "vertex_info[2]"};
	static_assert(offsetof(ShaderVertexInputInfo, pixel_input) == 0);
	for (size_t i = 0; i < reference.VertexStages().size(); i++) {
		// pixel_input points into its own state.
		const auto& a = state.vertex_info[i];
		const auto& b = reference.vertex_info[i];
		if ((a.pixel_input == &state.ps_input_info) != (b.pixel_input == &reference.ps_input_info) ||
		    BytesDiffer(state, reference, &a.pixel_input + 1, sizeof(a) - sizeof(a.pixel_input), offset)) {
			return Names[i];
		}
	}
	return nullptr;
}

// KYTY_DRAW_STATE_IN_PLACE=2: entries of a resolved draw state still holding the fill.
static std::atomic<uint64_t> g_draw_state_back_checked {0};
static std::atomic<uint64_t> g_draw_state_back_filled {0};

static bool HoldsFill(const void* data, size_t size) {
	const auto* bytes = static_cast<const unsigned char*>(data);
	for (size_t i = 0; i + 8 <= size; i += 8) {
		uint64_t word = 0;
		std::memcpy(&word, bytes + i, 8);
		if (word == 0xa5a5a5a5a5a5a5a5ull) return true;
	}
	return false;
}

static void CheckResolvedDrawState(const DrawRenderState& state) {
	bool filled = HoldsFill(&state.depth_info, sizeof(state.depth_info));
	for (uint32_t i = 0; i < std::max(state.color_count, 1u); i++) {
		filled = filled || HoldsFill(&state.color_info[i], sizeof(state.color_info[i]));
	}
	g_draw_state_back_checked.fetch_add(1, std::memory_order_relaxed);
	if (filled && g_draw_state_back_filled.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::printf("KYTY_DRAW_STATE_IN_PLACE=2: resolved targets hold the fill (colors=%u)\n",
		            state.color_count);
	}
}

// GPU thread: the same lookup on a value-initialized state (as PipelineRelookup does it), compared.
static void VerifyDrawStateLookup(CommandBuffer& buffer, const DrawRenderState& state,
                                  vk::PrimitiveTopology topology, bool single_sample) {
	static DrawRenderState reference;
	static uint64_t        compared = 0, diffs = 0, skipped = 0;
	if (state.tess_deferred) {
		skipped++; // its stages are still translating: a second lookup would wait for them
	} else {
		// The values of `= {}` (mode 0), with its padding set: the comparison leaves padding out anyway.
		std::memset(static_cast<void*>(&reference), 0, sizeof(reference));
		std::construct_at(&reference);
		reference.topology  = topology;
		g_pipeline_relookup = true;
		CpPipeline::SetInLookup(true);
		RefreshShaders(buffer, reference, single_sample);
		CpPipeline::SetInLookup(false);
		(void)CpPipeline::TakeHeapInline();
		g_pipeline_relookup = false;
		compared++;
		size_t      offset = 0;
		const char* field  = DrawStateLookupDiff(state, reference, offset);
		if (field != nullptr && ++diffs <= 16) {
			std::printf("KYTY_DRAW_STATE_IN_PLACE=2: %s differs at state byte %zu (0x%02x, reset 0x%02x)\n", field,
			            offset, reinterpret_cast<const unsigned char*>(&state)[offset],
			            reinterpret_cast<const unsigned char*>(&reference)[offset]);
		}
	}
	if ((compared + skipped) % 20000 == 0) {
		std::printf("KYTY_DRAW_STATE_IN_PLACE=2: compared=%llu diffs=%llu skipped=%llu resolved=%llu filled=%llu\n",
		            static_cast<unsigned long long>(compared), static_cast<unsigned long long>(diffs),
		            static_cast<unsigned long long>(skipped),
		            static_cast<unsigned long long>(g_draw_state_back_checked.load(std::memory_order_relaxed)),
		            static_cast<unsigned long long>(g_draw_state_back_filled.load(std::memory_order_relaxed)));
	}
}

bool RenderExecutor::PipelineDraw(CommandBuffer& buffer,
                                  const DrawIndexArgs* index_args, const DrawAutoArgs* auto_args) {
	const bool indexed  = index_args != nullptr;
	const auto source   = indexed ? index_args->offset_source : auto_args->offset_source;
	const auto indirect = indexed ? index_args->indirect.address : auto_args->indirect.address;
	const bool empty    = indexed ? index_args->index_count == 0 || index_args->instance_count == 0
	                              : auto_args->vertex_count == 0 || auto_args->instance_count == 0;
	// KYTY_QUEUE_INDIRECT_DRAWS: a record the GPU thread read; its patched SGPRs are in the shader
	// registers, copied into the record like the SET_SH_REG values of a direct draw.
	const bool walk  = source == DrawOffsetSource::IndirectArgs;
	const bool dump  = graphics_debug_dump_enabled();
	const bool queue_walk = walk && CpPipeline::QueueIndirectDraws();
	if (queue_walk && empty && !dump) {
		// Draws nothing: no drain (its body would only run the scheduler's pending operations, which the
		// next draw runs).
		if (PerfStats::Enabled()) {
			CpPipeline::NoteArgsFallback(CpPipeline::ArgsClass::WalkEmpty, 0, 0, 0);
		}
		return true;
	}
	if ((walk && !queue_walk) || indirect != 0 || empty || dump) {
		using C          = CpPipeline::ArgsClass;
		t_args_class     = dump ? C::Dump : indirect != 0 ? C::GpuRecords : walk ? (empty ? C::WalkEmpty : C::Walk) : C::Empty;
		CpPipeline::Note(CpPipeline::Stat::FallbackArgs);
		return false;
	}
	// Metadata operations, resolves and depth copies bind and copy targets themselves.
	const auto& hw = buffer.GetRegisters();
	const auto mode = static_cast<CbColorMode>(hw.GetColorControl().mode);
	if ((mode != CbColorMode::Normal && mode != CbColorMode::Disable) ||
	    (mode == CbColorMode::Disable && DepthStencilCopyRequested(hw))) {
		CpPipeline::Note(CpPipeline::Stat::FallbackTargets);
		return false;
	}
	if (!CpPipeline::Engaged()) {
		CpPipeline::Note(CpPipeline::Stat::FallbackFast);
		return false;
	}
	vk::PrimitiveTopology topology {};
	if (!DrawHasValidVertexShader(buffer.GetShaders()) ||
	    !GetDrawTopology(buffer.GetUserConfig(), topology)) {
		CpPipeline::Note(CpPipeline::Stat::FallbackShaders);
		return false;
	}
	NotePatchDraw(buffer.GetUserConfig()); // the body runs with a prepared state and does not count it
	static const bool initialized = [this] {
		m_context.GetPipelineCache().SetPrefetchHook(PipelinePrefetch, this);
		CpPipeline::Init(this, PipelineExecute, PipelineRelookup, PipelineFeedback);
		CpPipeline::SetHeapHook(PipelineHeap);
		return true;
	}();
	(void)initialized;

	auto&     record   = CpPipeline::Acquire();
	const int in_place = DrawStateInPlaceMode();
	ResetDrawStateForLookup(record.state, topology, in_place);
	const bool guessed    = GuessSingleSample(buffer.GetShaders().GetPs().ps_regs.data_addr);
	CpPipeline::SetInLookup(true);
	{
		CpSplitProf::LookupScope lookup;
		RefreshShaders(buffer, record.state, guessed, true);
	}
	CpPipeline::SetInLookup(false);
	bool heap = CpPipeline::TakeHeapInline();
	// KYTY_QUEUE_WRITER_DRAWS: a read inside the lookup met a queued writer the back could not finish
	// then (parked on a re-lookup): look up again once the back is idle.
	while (CpPipeline::TakeStaleLookup()) {
		CpPipeline::Drain();
		ResetDrawStateForLookup(record.state, topology, in_place);
		CpPipeline::SetInLookup(true);
		{
			CpSplitProf::LookupScope lookup;
			RefreshShaders(buffer, record.state, guessed, true);
		}
		CpPipeline::SetInLookup(false);
		// shortcut: an image heap draw begun by the stale lookup stays begun; redo the heap hook too
		// if a title ever shows a stale lookup on a heap draw ("PERF cpwriters ... stale").
		heap |= CpPipeline::TakeHeapInline();
	}
	if (in_place == 2) {
		VerifyDrawStateLookup(buffer, record.state, topology, guessed);
	}
	// KYTY_TESS_PRETRANSLATE: a skipped draw writes nothing, so queued records need not drain first.
	if (!heap && record.state.tess_deferred) {
		return true;
	}
	// A draw without a compiled vertex program is skipped inline, like the unqueued path does.
	const bool writes = !heap && record.state.vertex_info[0].stage && DrawWritesMemory(record.state);
	// KYTY_QUEUE_WRITER_DRAWS: the ranges a writer draw marks written (front only).
	static std::vector<std::pair<uint64_t, uint64_t>> write_ranges;
	const int  writer_mode = writes ? CpPipeline::WriterDrawsMode() : 0;
	const bool predicted   = writer_mode != 0 && PredictDrawWrites(record.state, write_ranges);
	const bool queue_write = predicted && CpPipeline::QueueWriterDraws();
	if (heap || !record.state.vertex_info[0].stage || (writes && !queue_write)) {
		// Later lookups may read what this draw writes, and the image heap is per draw: run it here.
		CpPipeline::Note(heap ? CpPipeline::Stat::InlineHeap : CpPipeline::Stat::InlineWrites);
		// The drain may serve a re-lookup of a queued draw, which rewrites the program cache's snapshots that
		// this draw's state points at when both share a program: keep this draw's own first.
		if (!CpPipeline::BackIdle()) CopySnapshots(record, false);
		CpPipeline::Drain();
		const bool verify = predicted && writer_mode == 2;
		if (verify) {
			CpPipeline::BeginVerifyDraw(&write_ranges);
		}
		const auto stage = heap ? DrawPrepared::LookedUpHeapBegun : DrawPrepared::LookedUp;
		if (indexed) {
			// submit_id 0: biased draws never reach the pipeline (DrawIndex/DrawAuto take GuestDraw first).
			DrawIndexBody(0, buffer, *index_args, &record.state, nullptr, stage);
		} else {
			DrawAutoBody(0, buffer, *auto_args, &record.state, nullptr, stage);
		}
		if (verify) {
			CpPipeline::EndVerifyDraw();
			CpPipeline::NoteWriterVerified();
			for (const auto& [address, size]: write_ranges) {
				CpPipeline::NotePendingWrite(address, size, true);
			}
		}
		return true;
	}
	if (writes) {
		// Before Publish: the ranges belong to this record.
		CpPipeline::NoteWriterQueued();
		for (const auto& [address, size]: write_ranges) {
			CpPipeline::NotePendingWrite(address, size, false);
		}
	}
	record.indexed   = indexed;
	if (indexed) {
		record.index_args = *index_args;
	} else {
		record.auto_args = *auto_args;
	}
	record.registers             = buffer.GetRegisters();
	record.user_config           = buffer.GetUserConfig();
	record.shaders               = buffer.GetShaders();
	record.guessed_single_sample = guessed;
	record.packet_epoch          = StreamPacketEpoch();
	if (CpPipeline::VerifyIndirectDraws()) {
		record.walk_patch = walk ? std::exchange(CpPipeline::FrontWalkPatch(), {}) : CpPipeline::WalkPatch {};
	}
	CopySnapshots(record, true);
	CpPipeline::Note(CpPipeline::Stat::Queued);
	CpPipeline::Publish();
	return true;
}

void RenderExecutor::PipelineExecute(void* context, CpPipeline::DrawRecord& record) {
	auto*                  self      = static_cast<RenderExecutor*>(context);
	auto&                  scheduler = self->m_context.GetCommandScheduler();
	ScopedRegisterOverride registers(record.registers, record.user_config, record.shaders);
	ScopedPacketEpoch      packet_epoch(record.packet_epoch);
	auto&                  buffer = scheduler.Current();
	if (CpPipeline::Stalled() && self->m_context.GetPipelineCache().ParallelEnabled()) {
		// A long frame (pipelines created one by one): start the queued draws' pipelines before this one
		// reaches its own miss, not only at the miss (records published since are looked at once).
		Common::LockGuard lock(self->m_context.GetMutex());
		PipelinePrefetch(self);
	}
	if (CpPipeline::VerifyIndirectDraws()) {
		CpPipeline::CheckWalkPatch(record.walk_patch, buffer.GetShaders());
	}
	if (record.indexed) {
		self->DrawIndexBody(0, buffer, record.index_args, &record.state, &record,
		                    DrawPrepared::LookedUp);
	} else {
		self->DrawAutoBody(0, buffer, record.auto_args, &record.state, &record,
		                   DrawPrepared::LookedUp);
	}
	// KYTY_IDLE_SUBMIT: the GPU thread only checks it between packets with an idle back thread.
	static std::atomic<int64_t> idle_submit_once {Common::OnceUnset};
	const auto idle_submit = static_cast<bool>(Common::Once(idle_submit_once, [] {
		return CommandScheduler::IdleSubmitEnabled();
	}));
	if (idle_submit && CpPipeline::IsBackThread() && scheduler.Active() &&
	    scheduler.IdleSubmitDue()) {
		PerfStats::Add(PerfStats::Counter::IdleSubmits, 1);
		scheduler.Flush();
		self->m_context.GetOcclusionQueries().Publish();
	}
}

void RenderExecutor::PipelineRelookup(void* context, CpPipeline::DrawRecord& record) {
	auto*                  self = static_cast<RenderExecutor*>(context);
	ScopedRegisterOverride registers(record.registers, record.user_config, record.shaders);
	auto&                  buffer = self->m_context.GetCommandScheduler().CurrentUnchecked();
	g_pipeline_relookup         = true;
	CpPipeline::SetInLookup(true);
	{
		CpSplitProf::LookupScope lookup;
		RefreshShaders(buffer, record.state, record.relookup_single_sample);
	}
	CpPipeline::SetInLookup(false);
	(void)CpPipeline::TakeHeapInline();
	g_pipeline_relookup = false;
	CopySnapshots(record, false);
}

void RenderExecutor::PipelineFeedback(void* /*context*/, const CpPipeline::DrawRecord& record) {
	if (!record.feedback_valid) {
		return;
	}
	auto& guess                                 = GetSingleSampleGuess();
	guess.last                                  = record.feedback_single_sample;
	guess.by_shader[record.feedback_ps_address] = record.feedback_single_sample;
}

void RenderExecutor::PipelinePrefetch(void* context) {
	auto* self  = static_cast<RenderExecutor*>(context);
	auto& cache = self->m_context.GetPipelineCache();
	// Back thread only: each queued record is looked at once.
	static uint64_t        scanned = 0;
	static DrawRenderState state;
	const auto             end = CpPipeline::Published();
	PerfStats::Add(PerfStats::Counter::PrefetchScans, 1);
	for (auto index = std::max(scanned, CpPipeline::Finished() + 1); index < end; index++) {
		const auto& record = CpPipeline::Queued(index);
		state              = record.state;
		PerfStats::Add(PerfStats::Counter::PrefetchRecords, 1);
		if (state.vertex_info[0].stage && PredictTargets(record, state)) {
			cache.Prefetch(record.registers, record.user_config, state,
			               {state.color_info, state.color_count},
			               self->AsyncBlockReason(state, false) != PerfStats::Counter::Count, index);
		} else {
			PerfStats::Add(PerfStats::Counter::PrefetchNoTargets, 1);
			if (PerfStats::CompileLogEnabled()) [[unlikely]] {
				PerfStats::CompileLogLine("F %" PRIu64 " %" PRIu64 " notargets", PerfStats::SteadyUs(), index);
			}
		}
	}
	scanned = std::max(scanned, end);
}

void RenderExecutor::PipelineHeap(void* context) {
	if (g_pipeline_relookup) {
		return;
	}
	static_cast<RenderExecutor*>(context)->m_context.GetImageHeap().BeginDraw();
}

bool RenderExecutor::ResolveColorTargets(CommandBuffer& buffer) {
	const auto& hw = buffer.GetRegisters();
	if (hw.GetColorControl().mode != 3) {
		return false;
	}

	if (!hw.GetRenderTarget(0).Bound() || !hw.GetRenderTarget(1).Bound()) {
		return false;
	}

	RenderColorInfo src {};
	RenderColorInfo dst {};
	ResolveRenderColorTarget(buffer, src, 0, true, true);
	ResolveRenderColorTarget(buffer, dst, 1, true, true);
	if (src.desc.info.data.address == dst.desc.info.data.address &&
	    src.guest_mip_level == dst.guest_mip_level &&
	    src.guest_array_layer == dst.guest_array_layer) {
		return true;
	}

	auto& cache = m_context.GetTextureCache();
	const ImageSubresourceRange written {dst.desc.view_info.base_level, 1,
	                                     dst.desc.view_info.base_layer, 1};
	cache.MarkGpuWritten(dst.image_id, &written);
	auto& source      = cache.GetImage(src.image_id);
	auto& destination = cache.GetImage(dst.image_id);
	destination.Resolve(source,
	                    {src.desc.view_info.base_level, 1, src.desc.view_info.base_layer, 1},
	                    written);
	return true;
}

} // namespace Libs::Graphics
