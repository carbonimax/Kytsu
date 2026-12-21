#include "graphics/host_gpu/renderer/colorRenderTarget.h"

#include "common/assert.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/aliasedColorPassPolicy.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/shader/shader.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <string_view>
#include <fmt/format.h>

namespace Libs::Graphics {

static bool DccAlphaOnMsb(const HW::ColorInfo& info) {
	switch (info.format) {
		case Prospero::ChannelLayout::k10_10_10_2:
		case Prospero::ChannelLayout::k10_10_10_2Float:
		case Prospero::ChannelLayout::k5_5_5_1: return true;
		case Prospero::ChannelLayout::k2_10_10_10:
		case Prospero::ChannelLayout::k1_5_5_5: return false;
		default: break;
	}
	const auto components =
	    Prospero::ResolveRenderTargetFormat(info.format, info.channel_type).components;
	if (components == 1) {
		return info.channel_order != Prospero::ChannelOrder::kStandard;
	}
	return components == 3 || info.channel_order == Prospero::ChannelOrder::kStandard ||
	       info.channel_order == Prospero::ChannelOrder::kAlt;
}

const GuestCmaskClear* FindSharedGuestCmaskClear(const GraphicContext& graphics,const HW::Context& context,uint32_t slot,
                                                std::span<const GuestCmaskClear> plans,
                                                const TextureCache::ImageDesc& image) {
    if (context.GetColorControl().mode!=1 || image.info.metadata.kind!=ImageMetadataKind::Cmask || slot>=plans.size()) return nullptr;
    const auto& target=context.GetRenderTarget(slot);
    for (uint32_t earlier=0;earlier<slot;++earlier) {
        const auto& plan=plans[earlier];
        if (!plan.ready || context.GetRenderTarget(earlier)!=target || !plan.source.IsCompatible(image.info) ||
            !plan.Matches(image.info,image.view_info)) continue;
        const uint32_t active=(1u<<earlier)|(1u<<slot);
        AliasedColorTargets merge;
        if (PlanAliasedColorTargets(graphics,context,active,merge).empty()) {
            if (merge.slot[slot]==earlier && merge.component_mask[slot]) return &plan;
        } else {
            uint32_t passes=0;
            if (PlanAliasedColorPasses(graphics,context,active,passes).empty() && passes==active) return &plan;
        }
    }
    return nullptr;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::ResolveRenderColorTarget(CommandBuffer& buffer, RenderColorInfo& r,
                                              uint32_t rt_slot, bool ignore_target_mask,
                                              bool exact_format, TextureCache::FindImageMemo* memo,
                                              bool prepare_only) {
	KYTY_PROFILER_FUNCTION();
	const auto& hw = buffer.GetRegisters();

	const auto& rt      = hw.GetRenderTarget(rt_slot);
	auto        mask    = render_target_mask_slot(hw.GetRenderTargetMask(), rt_slot);
	if (ignore_target_mask && rt.base.addr != 0 && mask == 0) {
		mask = 0x0f;
	}
	// Biased CB_COLOR_CONTROL.MODE=Disable writes no color: no target is leased, bound or published.
	if (Common::GuestMemory::base && hw.GetColorControl().mode == 0) {
		mask = 0;
	}

	r             = {};
	r.target_slot = rt_slot;

	if (rt.base.addr == 0 || mask == 0) {
		if (graphics_debug_dump_enabled()) {
			static std::atomic_uint log_count = 0;
			const auto              log_id    = log_count.fetch_add(1, std::memory_order_relaxed);
			if (log_id < 128) {
				LOGF("RenderColorTarget: no color output slot=%" PRIu32 " base=0x%010" PRIx64
				     " slot_mask=0x%01" PRIx32 " target_mask=0x%08" PRIx32 "\n",
				     rt_slot, rt.base.addr, mask, hw.GetRenderTargetMask());
			}
		}

		return true;
	}
	// EQAA (coverage samples > color fragments, e.g. 4 samples / 2 fragments): the host target
	// stores one sample per color fragment, matching the depth target such games bind. The extra
	// coverage samples are dropped.
	const auto samples = render_sample_count(rt.attrib.num_fragments);
	// Upstream approximates the 4-coverage/2-fragment case with 2x MSAA; the fork accepts every
	// EQAA layout the same way (one host sample per color fragment). Warn once either way.
	const bool approximate_eqaa = rt.attrib.num_samples > rt.attrib.num_fragments;
	if (approximate_eqaa) {
		static std::atomic_bool logged = false;
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Warning: approximating EQAA with one host sample per color fragment.\n");
		}
	}
	if (samples == 0 || rt.attrib.num_fragments > rt.attrib.num_samples) {
		EXIT("unsupported render-target sample configuration: samples=%u fragments=%u\n",
		     rt.attrib.num_samples, rt.attrib.num_fragments);
	}
	const uint32_t levels = rt.attrib2.num_mip_levels + 1u;
	if (rt.attrib3.dimension > 2u) {
		EXIT("unsupported render-target dimension: %u\n", rt.attrib3.dimension);
	}
	// 1D targets are 2D images one texel high.
	const bool is_1d  = rt.attrib3.dimension == 0u;
	const bool volume = rt.attrib3.dimension == 2u;
	if (is_1d && rt.attrib2.height != 0) {
		EXIT("1D render target has nonzero height: %u\n", rt.attrib2.height);
	}
	if (!volume && rt.attrib3.depth != 0) {
		EXIT("non-3D render target has nonzero depth: %u\n", rt.attrib3.depth);
	}
	if (is_1d && samples != 1) {
		EXIT("multisampled 1D render targets are unsupported\n");
	}
	if (volume && samples != 1) {
		EXIT("multisampled 3D render targets are unsupported\n");
	}
	const uint32_t depth = volume ? rt.attrib3.depth + 1u : 1u;
	// For volumes, CB_COLOR_VIEW bounds exported slices; ATTRIB3 defines storage depth.
	// The host attachment contains only the selected slices that exist in this mip.
	const uint32_t last_layer = volume
	                                ? std::min(rt.view.last_array_slice_index,
	                                           std::max(depth >> rt.view.current_mip_level, 1u) - 1u)
	                                : rt.view.last_array_slice_index;
	if (rt.view.base_array_slice_index > last_layer) {
		EXIT("invalid render-target view: base=%u last=%u\n", rt.view.base_array_slice_index,
		     last_layer);
	}
	const auto view = ResolveTargetViewInfo(rt.view.base_array_slice_index, last_layer);
	if (graphics_debug_dump_enabled()) {
		static std::atomic_uint log_count = 0;
		const auto              log_id    = log_count.fetch_add(1, std::memory_order_relaxed);
		if (log_id < 128) {
			LOGF("RenderColorTarget: inspect slot=%" PRIu32 " base=0x%010" PRIx64
			     " mask=0x%01" PRIx32 " attrib2_width=%" PRIu32 " attrib2_height=%" PRIu32
			     " attrib3_tile=0x%08" PRIx32 " attrib3_dim=0x%08" PRIx32 " fmt=0x%08" PRIx32
			     " nfmt=0x%08" PRIx32 " order=0x%08" PRIx32 "\n",
			     rt_slot, rt.base.addr, mask, rt.attrib2.width, rt.attrib2.height,
			     static_cast<uint32_t>(rt.attrib3.tile_mode), rt.attrib3.dimension,
			     static_cast<uint32_t>(rt.info.format), static_cast<uint32_t>(rt.info.channel_type),
			     static_cast<uint32_t>(rt.info.channel_order));
		}
	}

	const bool tile         = rt.attrib3.tile_mode != Prospero::TileMode::kLinear;
	const bool depth_tile   = rt.attrib3.tile_mode == Prospero::TileMode::kDepth;
	bool       texture_tile = false;
	switch (rt.attrib3.tile_mode) {
		case Prospero::TileMode::kStandard256B:
		case Prospero::TileMode::kStandard4KB:
		case Prospero::TileMode::kStandard64KB:
		case Prospero::TileMode::kDepth: texture_tile = true; break;
		case Prospero::TileMode::kLinear:
		case Prospero::TileMode::kRenderTarget: break;
		default: EXIT("unknown tile mode: %u\n", static_cast<uint32_t>(rt.attrib3.tile_mode));
	}
	if (samples > 1 && (!tile || levels != 1)) {
		EXIT("multisampled render targets require a single-mip tiled surface\n");
	}
	if (texture_tile && samples != 1) {
		EXIT("texture-tiled color render targets do not support multisampling\n");
	}
	if (volume && !tile) {
		EXIT("linear 3D render targets are unsupported\n");
	}

	const uint32_t width  = rt.attrib2.width + 1;
	const uint32_t height = rt.attrib2.height + 1;
	const auto target_format =
	    TextureGetRenderTargetFormat(m_context.GetGraphics(), rt.info.format, rt.info.channel_type,
	                                 rt.info.channel_order);
	// A surface with one stored level starts every MIP_LEVEL at the base address, so a level with
	// mip 0's padded pitch aliases mip 0's top-left texels.
	uint32_t mip = rt.view.current_mip_level;
	if (mip != 0 && levels == 1 && samples == 1 && !volume &&
	    TileGetTexturePitch(target_format.guest_format, std::max(width >> mip, 1u),
	                        rt.attrib3.tile_mode) ==
	        TileGetTexturePitch(target_format.guest_format, width, rt.attrib3.tile_mode)) {
		mip = 0;
	}
	if (mip >= levels) {
		EXIT("unsupported render-target mip range: current=%u levels=%u\n",
		     rt.view.current_mip_level, levels);
	}
	const auto bytes_per_element = target_format.bytes_per_element;
	if (bytes_per_element == 0) {
		EXIT("render-target format has no valid element size\n");
	}
	const auto transfer_format = ImageOps::RenderTargetTransferFormat(bytes_per_element);
	TileTextureBlockLayout texture_tile_layout {};
	if (texture_tile &&
	    (!TileGetTextureBlockLayout(transfer_format, rt.attrib3.tile_mode, volume,
	                                texture_tile_layout) ||
	     (rt.base.addr & (texture_tile_layout.block.block_size - 1u)) != 0 ||
	     rt.info.fmask_compression_enable || rt.info.fmask_data_compression_disable ||
	     rt.info.fmask_one_frag_mode || rt.info.cmask_fast_clear_enable ||
	     rt.info.dcc_compression_enable || rt.cmask.addr != 0 || rt.fmask.addr != 0 ||
	     rt.dcc_addr.addr != 0 || rt.dcc.data_write_on_dcc_clear_to_reg)) {
		EXIT("unsupported texture-tiled render target: addr=0x%016" PRIx64 " tile=%u"
		     " dimension=%u depth=%u levels=%u layer=%u/%u samples=%u fragments=%u bpe=%u"
		     " cmask=0x%016" PRIx64 " fmask=0x%016" PRIx64 " dcc=0x%016" PRIx64 "\n",
		     rt.base.addr, static_cast<uint32_t>(rt.attrib3.tile_mode), rt.attrib3.dimension,
		     rt.attrib3.depth, levels, view.base_layer, view.image_layers, rt.attrib.num_samples,
		     rt.attrib.num_fragments, bytes_per_element, rt.cmask.addr, rt.fmask.addr,
		     rt.dcc_addr.addr);
	}
	if (depth_tile && (is_1d || volume || view.base_layer != 0 || view.image_layers != 1)) {
		EXIT("unsupported depth-tiled color render-target view: dimension=%u depth=%u"
		     " layer=%u/%u\n",
		     rt.attrib3.dimension, rt.attrib3.depth, view.base_layer, view.image_layers);
	}
	auto& desc = r.desc;
	desc.type              = TextureCache::BindingType::RenderTarget;
	desc.info.data            = {rt.base.addr, 0};
	desc.info.pixel_format = target_format.format;
	desc.info.guest_format = target_format.guest_format;
	desc.info.type         = volume ? Prospero::ImageType::kColor3D : Prospero::ImageType::kColor2D;
	desc.info.extent       = {width, height, depth};
	desc.info.resources       = {levels, volume ? 1u : view.image_layers};
	desc.info.bytes_per_block = bytes_per_element;
	desc.info.samples         = samples;
	desc.info.tile_mode       = rt.attrib3.tile_mode;
	if (!volume && rt.attrib3.tile_mode == Prospero::TileMode::kRenderTarget &&
	    levels > std::bit_width(std::max(width, height))) {
		EXIT("unsupported render-target mip count\n");
	}
	desc.info.UpdateSize();
	if (!desc.info.data.Valid()) {
		EXIT("render-target backing range is invalid\n");
	}
	const bool has_dcc        = rt.info.dcc_compression_enable && rt.dcc_addr.addr != 0;
	const bool has_cmask      = !rt.info.dcc_compression_enable && rt.info.cmask_fast_clear_enable &&
	                            rt.cmask.addr != 0 &&
	                            !rt.attrib3.write_vrs_rate_hint_to_cmask;
	if (has_dcc || has_cmask) {
		TileSizeAlign metadata_size {};
		const auto layers = volume ? depth : view.image_layers;
		if (has_dcc) {
			(void)TileGetDccSize(width, height, layers, bytes_per_element, levels,
			                     rt.attrib3.tile_mode, metadata_size, rt.attrib.num_fragments);
			desc.info.metadata.dcc_alpha_msb = DccAlphaOnMsb(rt.info);
		} else {
			(void)TileGetCmaskSize(width, height, layers, levels, metadata_size);
		}
		// DCC owns the clear when both planes are enabled.
		desc.info.metadata.kind = has_dcc ? ImageMetadataKind::Dcc : ImageMetadataKind::Cmask;
		desc.info.metadata.range = {has_dcc ? rt.dcc_addr.addr : rt.cmask.addr, metadata_size.size};
		desc.info.metadata.clear_word =
		    rt.clear_word0.word0 | (uint64_t {rt.clear_word1.word1} << 32u);
		desc.info.metadata.clear_register_valid = true;
		if (Common::GuestMemory::base && has_dcc) TextureCache::NoteGuestDccClear(desc.info.metadata.range.address, desc.info.metadata.clear_word);
	}
	desc.view_info.format = target_format.format;
	desc.view_info.type =
	    view.layer_count == 1 ? vk::ImageViewType::e2D : vk::ImageViewType::e2DArray;
	desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
	desc.view_info.base_level  = mip;
	desc.view_info.level_count = 1;
	desc.view_info.base_layer  = view.base_layer;
	desc.view_info.layer_count = view.layer_count;
	desc.view_info.usage       = vk::ImageUsageFlagBits::eColorAttachment;
    if (Common::GuestMemory::base) {
        if (!m_guest_draw_resources || !m_guest_clears) EXIT("GUEST_DRAW_REFUSED phase=target_scope\n");
        auto& plan=(*m_guest_clears)[rt_slot];
        const auto* shared=ignore_target_mask ? nullptr : FindSharedGuestCmaskClear(buffer.GetGraphics(),hw,rt_slot,*m_guest_clears,desc);
        if (prepare_only && !shared) {
            using namespace LibKernel::Memory;
            DirectCpuLease lease;
            GpuCodeRefusal refusal{};
            DirectCpuStatus status;
            const char* step="acquire";
            {
                const GpuCodeRefusalScope scope(refusal);
                status=AcquireDirectGpuDrawWriteSpan(desc.info.data.address,desc.info.data.size,lease,/*color_image=*/true);
                if (status==DirectCpuStatus::Ready) { step="prepare"; status=PrepareDirectCpu(lease,rt.attrib.num_samples==0 && TextureCache::GuestVideoOutColorFootprint(desc.info,desc.info.data)); }
            }
            if (status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) {
                RecordGuestDrawSuspension("color_target",status,refusal.site ? refusal.site : step);
                return false;
            }
            if (status==DirectCpuStatus::CoherenceUnavailable && refusal.site &&
                std::string_view(refusal.site)=="acquire.live_lease") {
                const auto held_address=refusal.details[7];
                const auto held_width=refusal.details[8];
                const bool same_draw=std::ranges::any_of(*m_guest_draw_resources,[&](const auto& prior) {
                    return prior.Access()==DirectCpuAccess::GpuDrawWriteSpan &&
                           prior.GuestAddress()==held_address && prior.Width()==held_width;
                });
                std::fprintf(stderr,"GUEST_DRAW_COLOR_LEASE_CONFLICT slot=%u mode=%u mask=%08x held_va=%" PRIx64
                             " held_width=%" PRIx64 " same_draw=%u first_slot_base=%" PRIx64
                             " metadata=%u\n",unsigned(rt_slot),unsigned(hw.GetColorControl().mode),
                             hw.GetRenderTargetMask(),held_address,held_width,unsigned(same_draw),
                             uint64_t(hw.GetRenderTarget(0).base.addr),unsigned(desc.info.metadata.kind));
                for (uint32_t earlier=0;earlier<rt_slot;++earlier) {
                    const auto& prior=(*m_guest_clears)[earlier];
                    const auto& previous=hw.GetRenderTarget(earlier);
                    AliasedColorTargets merge;
                    const auto reason=PlanAliasedColorTargets(buffer.GetGraphics(),hw,(1u<<earlier)|(1u<<rt_slot),merge);
                    std::fprintf(stderr,"GUEST_DRAW_CMASK_CONFLICT earlier=%u ready=%u prior_metadata=%u regs_equal=%u"
                                 " image_compatible=%u plan_matches=%u prior_cmask=%" PRIx64 " cmask=%" PRIx64
                                 " prior_clear=%" PRIx64 " clear=%" PRIx64 " merge_destination=%u merge_reason=%s\n",
                                 earlier,unsigned(prior.ready),unsigned(prior.source.metadata.kind),unsigned(previous==rt),
                                 unsigned(prior.source.IsCompatible(desc.info)),unsigned(prior.Matches(desc.info,desc.view_info)),
                                 uint64_t(previous.cmask.addr),uint64_t(rt.cmask.addr),prior.source.metadata.clear_word,
                                 desc.info.metadata.clear_word,unsigned(merge.slot[rt_slot]),reason.empty() ? "none" : reason.c_str());
                }
            }
            if (status!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=target_ownership step=%s status=%u slot=%u address=%" PRIx64 " size=%" PRIx64 " site=%s fields=%s values=%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 ",%" PRIx64 "\n",
                step,unsigned(status),unsigned(rt_slot),desc.info.data.address,desc.info.data.size,refusal.site ? refusal.site : "absent",refusal.fields ? refusal.fields : "none",
                refusal.details[0],refusal.details[1],refusal.details[2],refusal.details[3],refusal.details[4],refusal.details[5],refusal.details[6],refusal.details[7],refusal.details[8]);
            static std::atomic_flag large_target_logged=ATOMIC_FLAG_INIT;
            if (lease.Width()>DirectGpuDrawSpanLimit && !large_target_logged.test_and_set(std::memory_order_relaxed))
                std::fprintf(stderr,"GUEST_DRAW_LARGE_COLOR_TARGET slot=%u address=%" PRIx64 " size=%" PRIx64 " extent=%ux%ux%u bpe=%u levels=%u layers=%u samples=%u tile=%u metadata=%u\n",
                    unsigned(rt_slot),lease.GuestAddress(),lease.Width(),unsigned(width),unsigned(height),unsigned(depth),unsigned(bytes_per_element),unsigned(levels),unsigned(desc.info.resources.layers),unsigned(samples),unsigned(rt.attrib3.tile_mode),unsigned(desc.info.metadata.kind));
            m_guest_draw_resources->push_back(std::move(lease));
            if (desc.info.HasMetadata()) {
                const char* reason=nullptr;
                if (desc.info.metadata.kind==ImageMetadataKind::Cmask) reason=TextureCache::PlanGuestCmaskClear(desc,plan);
                else {
                    const auto& cc=hw.GetColorControl(); const bool metadata_pass=cc.mode==2 || cc.mode==6;
                    // The previous gate, kept only to report the targets this batch newly admits.
                    const bool legacy_refused=(hw.GetColorControl().mode!=2 && hw.GetColorControl().mode!=6) || hw.GetColorControl().op!=0xcc || mask!=0xf || rt.attrib.force_dest_alpha_to_one || rt.info.format!=Prospero::ChannelLayout::k16_16_16_16 || rt.info.channel_type!=Prospero::ChannelType::kFloat || rt.info.channel_order!=Prospero::ChannelOrder::kStandard || !rt.dcc.data_write_on_dcc_clear_to_reg || rt.dcc.dcc_clear_key_enable || rt.dcc.color_transform || rt.dcc.max_uncompressed_block_size!=2 || rt.dcc.max_compressed_block_size!=1 || rt.dcc.independent_block_size!=HW::ColorDccControl::IndependentBlockSize::Bytes128 || rt.dcc.overwrite_combiner_disable || !rt.attrib3.metadata_pipe_aligned || rt.attrib.num_samples || rt.attrib.num_fragments || rt.attrib2.num_mip_levels || rt.view.current_mip_level || rt.view.base_array_slice_index || rt.view.last_array_slice_index;
                    // A metadata pass expands keys and writes every channel; a normal draw renders over the expanded plane. The planner decodes
                    // the clear in the view format. Uniform keys never use the compressed-block encoding (block sizes, color transform,
                    // combiner), which the native path does not read either; the key layout (pipe alignment, block size, clear key) stays.
                    const bool pass_refused=metadata_pass ? cc.op!=0xcc || mask!=0xf || rt.attrib.force_dest_alpha_to_one : cc.mode!=1;
                    const bool layout_refused=rt.dcc.dcc_clear_key_enable || rt.dcc.max_uncompressed_block_size!=2 || !rt.attrib3.metadata_pipe_aligned || rt.attrib.num_samples || rt.attrib.num_fragments || rt.attrib2.num_mip_levels || rt.view.current_mip_level || rt.view.base_array_slice_index || rt.view.last_array_slice_index;
                    const bool context_refused=(rt.info.cmask_fast_clear_enable && !rt.cmask.addr) || rt.info.fmask_compression_enable || rt.info.fmask_data_compression_disable || rt.info.fmask_one_frag_mode || rt.attrib3.write_vrs_rate_hint_to_cmask;
                    static std::atomic<uint32_t> widened_prints{0};
                    const bool legacy_context_refused=!rt.info.cmask_fast_clear_enable || !rt.cmask.addr || context_refused;
                    const auto print_controls=[&](const char* why) { std::fprintf(stderr,"GUEST_DRAW_DCC_CONTROLS reason=%s slot=%u refused=%u,%u,%u legacy=%u mode=%u op=%x mask=%x force_alpha=%u format=%u type=%u order=%u view_format=%u bpe=%u data_write=%u clear_key=%u transform=%u max_uncomp=%u max_comp=%u independent=%u combiner_off=%u pipe_aligned=%u samples=%u fragments=%u mips=%u mip=%u slices=%u-%u cmask_fc=%u cmask=%llx fmask=%u,%u,%u vrs=%u dcc=%llx+%llx data=%llx extent=%ux%u\n",why,unsigned(rt_slot),unsigned(pass_refused),unsigned(layout_refused),unsigned(context_refused),unsigned(legacy_refused || legacy_context_refused),unsigned(cc.mode),unsigned(cc.op),unsigned(mask),unsigned(rt.attrib.force_dest_alpha_to_one),unsigned(rt.info.format),unsigned(rt.info.channel_type),unsigned(rt.info.channel_order),unsigned(desc.view_info.format),unsigned(desc.info.bytes_per_block),unsigned(rt.dcc.data_write_on_dcc_clear_to_reg),unsigned(rt.dcc.dcc_clear_key_enable),unsigned(rt.dcc.color_transform),unsigned(rt.dcc.max_uncompressed_block_size),unsigned(rt.dcc.max_compressed_block_size),unsigned(rt.dcc.independent_block_size),unsigned(rt.dcc.overwrite_combiner_disable),unsigned(rt.attrib3.metadata_pipe_aligned),unsigned(rt.attrib.num_samples),unsigned(rt.attrib.num_fragments),unsigned(rt.attrib2.num_mip_levels),unsigned(rt.view.current_mip_level),unsigned(rt.view.base_array_slice_index),unsigned(rt.view.last_array_slice_index),unsigned(rt.info.cmask_fast_clear_enable),(unsigned long long)rt.cmask.addr,unsigned(rt.info.fmask_compression_enable),unsigned(rt.info.fmask_data_compression_disable),unsigned(rt.info.fmask_one_frag_mode),unsigned(rt.attrib3.write_vrs_rate_hint_to_cmask),(unsigned long long)desc.info.metadata.range.address,(unsigned long long)desc.info.metadata.range.size,(unsigned long long)desc.info.data.address,unsigned(width),unsigned(height)); };
                    if (pass_refused || layout_refused || context_refused) print_controls(pass_refused || layout_refused ? "dcc_zero_controls" : "dcc_zero_context");
                    else if ((legacy_refused || legacy_context_refused) && widened_prints.fetch_add(1)<8) print_controls("admitted");
                    if (pass_refused || layout_refused) EXIT("GUEST_DRAW_REFUSED phase=dcc_zero_controls\n");
                    TileSizeAlign cmask{};
                    if (context_refused || (rt.info.cmask_fast_clear_enable && !TileGetCmaskSize(width,height,1,1,cmask))) EXIT("GUEST_DRAW_REFUSED phase=dcc_zero_context\n");
                    reason=TextureCache::PlanGuestDccZeroClear(desc,rt.info.cmask_fast_clear_enable ? rt.cmask.addr : 0,rt.info.cmask_fast_clear_enable ? cmask.size : 0,plan);
                    if (reason && reason!=TextureCache::kGuestPlanRetry) print_controls(reason);
                }
                if (reason==TextureCache::kGuestPlanRetry) {
                    RecordGuestDrawSuspension("color_target",{},"metadata_plan");
                    return false;
                }
                if (reason) EXIT("GUEST_DRAW_REFUSED phase=%s\n",reason);
            }
        } else {
            const auto found=std::find_if(m_guest_draw_resources->begin(),m_guest_draw_resources->end(),[&](const auto& lease) { return lease.GuestAddress()==desc.info.data.address && lease.Width()==desc.info.data.size; });
            if (found==m_guest_draw_resources->end()) EXIT("GUEST_DRAW_REFUSED phase=target_changed\n");
        }
        const auto& prepared=shared ? *shared : plan;
        if (prepared.ready) {
            if (!prepared.Matches(desc.info,desc.view_info) || !TextureCache::GuestCmaskClearCurrent(prepared)) EXIT("GUEST_DRAW_REFUSED phase=metadata_changed\n");
            desc.guest_cmask=&prepared;
            desc.info.metadata={};
        }
        if (prepare_only && shared) {
            static std::atomic_flag logged=ATOMIC_FLAG_INIT;
            if (!logged.test_and_set(std::memory_order_relaxed))
                std::fprintf(stderr,"GUEST_DRAW_SHARED_CMASK slot=%u earlier=%zu data=%" PRIx64 "+%" PRIx64 "\n",
                             unsigned(rt_slot),size_t(shared-m_guest_clears->data()),desc.info.data.address,desc.info.data.size);
        }
        if (prepare_only) return true;
    }
	auto& texture_cache        = m_context.GetTextureCache();
	r.guest_mip_level          = mip;
	r.guest_array_layer        = view.base_layer;
	{
		PerfStats::ScopedTimer find_timer(PerfStats::Counter::TgtFindNs, PerfStats::t_target_prof);
		r.image_id = texture_cache.FindImage(r.desc, exact_format, memo);
	}
	r.export_mapping = target_format.export_mapping;
	BindRenderTarget(r.image_id);
	return true;
}

std::string CheckAliasedColorPasses(std::span<const RenderColorInfo>   colors,
                                    const RenderDepthInfo&             depth,
                                    std::span<PreparedBindings* const> stages,
                                    std::span<const GuestRange>        fixed_reads) {
	EXIT_IF(colors.empty());
	const auto& target = colors.front();
	for (const auto& color: colors) {
		if (color.image_id != target.image_id || !(color.desc.view_info == target.desc.view_info) ||
		    color.desc.info.samples != 1) {
			return fmt::format("V1 slot {} does not resolve to the single-sample view of slot {}",
			                   color.target_slot, target.target_slot);
		}
	}
	if (depth.image_id && depth.AttachmentWriteAspects()) {
		return "V2 the draw writes depth or stencil";
	}
	const auto& surface  = target.desc.info.data;
	const auto  overlaps = [&](uint64_t address, uint64_t size) {
		return size != 0 && address < surface.End() && surface.address < address + size;
	};
	for (const auto* stage: stages) {
		const auto& program = *stage->runtime->program;
		const auto  write =
		    AliasedPassStageWrite(program.info, program.bindings, program.has_address_writes);
		if (!write.empty()) {
			return fmt::format("V3 shader stage {} may write memory or GDS: {}",
			                   static_cast<uint32_t>(program.stage), write);
		}
		for (const auto& source: stage->buffer_sources) {
			if (overlaps(source.address, source.size)) {
				return fmt::format("V4 shader stage {} reads the target surface through a buffer",
				                   static_cast<uint32_t>(program.stage));
			}
		}
		for (const auto& image: stage->images) {
			if (image.image_id == target.image_id ||
			    overlaps(image.desc.info.data.address, image.desc.info.data.size)) {
				return fmt::format("V4 shader stage {} reads the target surface through an image",
				                   static_cast<uint32_t>(program.stage));
			}
		}
	}
	for (const auto& range: fixed_reads) {
		if (overlaps(range.address, range.size)) {
			return "V4 a vertex or index fetch reads the target surface";
		}
	}
	return {};
}

} // namespace Libs::Graphics
