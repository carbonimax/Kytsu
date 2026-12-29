#include "graphics/host_gpu/renderer/depthRenderTarget.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"

#include <algorithm>
#include <chrono>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <mutex>
#include <optional>
#include <span>

namespace Libs::Graphics {

[[noreturn]] static void DepthFatal(const char* format, ...) {
	std::fputs("Depth target fatal: ", stderr);
	va_list args;
	va_start(args, format);
	std::vfprintf(stderr, format, args);
	va_end(args);
	std::fputc('\n', stderr);
	std::fflush(stderr);
	EXIT("unsupported render state; details were printed above\n");
}

// Counts a draw that takes one of the paths below; the count at each power of two, 0 between them.
static uint32_t CountDraw(std::atomic<uint32_t>& draws) {
	const auto count = draws.fetch_add(1, std::memory_order_relaxed) + 1;
	return std::has_single_bit(count) ? count : 0;
}

static bool ComparesStencil(uint8_t compare, uint8_t compare_mask) {
	return compare != static_cast<uint8_t>(vk::CompareOp::eAlways) &&
	       compare != static_cast<uint8_t>(vk::CompareOp::eNever) && compare_mask != 0;
}

static bool ReadsStencilOperationValue(Prospero::StencilOp operation) {
	switch (operation) {
		case Prospero::StencilOp::kKeep:
		case Prospero::StencilOp::kZero:
		case Prospero::StencilOp::kOnes:
		case Prospero::StencilOp::kReplaceTest:
		case Prospero::StencilOp::kInvert: return false;
		default: return true;
	}
}

ShaderStencilExport ResolveStencilExport(const HW::Context& registers, bool supported) {
	const auto& db            = registers.GetShaderRegisters().db_shader_control;
	const auto& target        = registers.GetDepthRenderTarget();
	const auto& depth_control = registers.GetDepthControl();
	if ((!db.shader_stencil_test_export_enable && !db.shader_stencil_op_export_enable) ||
	    !depth_control.stencil_enable ||
	    target.stencil_info.format == Prospero::StencilFormat::kInvalid) {
		return ShaderStencilExport::None;
	}
	const auto& control  = registers.GetStencilControl();
	const auto& mask     = registers.GetStencilMask();
	const bool  writable = !registers.GetRenderControl().stencil_clear_enable &&
	                       !target.depth_view.stencil_write_disable;

	bool       test_value      = false;
	bool       replaces        = false;
	bool       other_operation = false;
	const auto add_face        = [&](uint8_t compare, uint8_t compare_mask, uint8_t write_mask,
	                                 const std::array<uint8_t, 3>& operations) {
		test_value |= ComparesStencil(compare, compare_mask);
		if (!writable || write_mask == 0) {
			return;
		}
		for (const auto value: operations) {
			const auto operation = static_cast<Prospero::StencilOp>(value);
			test_value |= operation == Prospero::StencilOp::kReplaceTest;
			replaces |= operation == Prospero::StencilOp::kReplaceOp;
			other_operation |= operation != Prospero::StencilOp::kReplaceOp &&
			                   ReadsStencilOperationValue(operation);
		}
	};
	add_face(depth_control.stencilfunc, mask.stencil_mask, mask.stencil_writemask,
	         {control.stencil_fail, control.stencil_zpass, control.stencil_zfail});
	if (depth_control.backface_enable) {
		add_face(depth_control.stencilfunc_bf, mask.stencil_mask_bf, mask.stencil_writemask_bf,
		         {control.stencil_fail_bf, control.stencil_zpass_bf, control.stencil_zfail_bf});
	}

	const bool exports_test = db.shader_stencil_test_export_enable && test_value;
	const bool exports_operation =
	    db.shader_stencil_op_export_enable && (replaces || other_operation);
	if (!exports_test && !exports_operation) {
		return ShaderStencilExport::None;
	}
	if (supported && !db.depth_before_shader) {
		if (exports_test && !exports_operation && !replaces) {
			return ShaderStencilExport::Test;
		}
		if (exports_operation && !test_value && !other_operation) {
			return ShaderStencilExport::Operation;
		}
	}
	static std::atomic_bool warned = false;
	if (!warned.exchange(true, std::memory_order_relaxed)) {
		LOGF("Pixel shader stencil export is ignored: host support=%d test=%d operation=%d "
		     "early tests=%d, the draw needs test=%d replace=%d other=%d\n",
		     supported, db.shader_stencil_test_export_enable, db.shader_stencil_op_export_enable,
		     db.depth_before_shader, test_value, replaces, other_operation);
	}
	return ShaderStencilExport::None;
}

// The host operation for every written bit, or nothing when the guest one treats them differently.
static std::optional<vk::StencilOp> ConvertStencilOp(uint8_t value, uint8_t write_mask,
                                                     uint8_t             op_value,
                                                     ShaderStencilExport stencil_export) {
	if (write_mask == 0) {
		return vk::StencilOp::eKeep;
	}
	switch (static_cast<Prospero::StencilOp>(value)) {
		case Prospero::StencilOp::kKeep: return vk::StencilOp::eKeep;
		case Prospero::StencilOp::kZero: return vk::StencilOp::eZero;
		case Prospero::StencilOp::kReplaceTest: return vk::StencilOp::eReplace;
		case Prospero::StencilOp::kReplaceOp:
			if (stencil_export != ShaderStencilExport::Operation && (op_value & write_mask) == 0) {
				return vk::StencilOp::eZero;
			}
			return vk::StencilOp::eReplace;
		case Prospero::StencilOp::kAddClamp: return vk::StencilOp::eIncrementAndClamp;
		case Prospero::StencilOp::kSubClamp: return vk::StencilOp::eDecrementAndClamp;
		case Prospero::StencilOp::kInvert: return vk::StencilOp::eInvert;
		case Prospero::StencilOp::kAddWrap: return vk::StencilOp::eIncrementAndWrap;
		case Prospero::StencilOp::kSubWrap: return vk::StencilOp::eDecrementAndWrap;
		case Prospero::StencilOp::kXor:
			if ((write_mask & op_value) == 0) {
				return vk::StencilOp::eKeep;
			}
			if ((write_mask & ~op_value) != 0) {
				return std::nullopt;
			}
			return vk::StencilOp::eInvert;
		default: return std::nullopt;
	}
}

static uint8_t StencilResult(Prospero::StencilOp operation, uint8_t stencil, uint8_t test_value,
                             uint8_t op_value) {
	switch (operation) {
		case Prospero::StencilOp::kZero: return 0;
		case Prospero::StencilOp::kOnes: return 0xff;
		case Prospero::StencilOp::kReplaceTest: return test_value;
		case Prospero::StencilOp::kReplaceOp: return op_value;
		case Prospero::StencilOp::kInvert: return ~stencil;
		case Prospero::StencilOp::kAnd: return stencil & op_value;
		case Prospero::StencilOp::kOr: return stencil | op_value;
		case Prospero::StencilOp::kXor: return stencil ^ op_value;
		case Prospero::StencilOp::kNand: return ~(stencil & op_value);
		case Prospero::StencilOp::kNor: return ~(stencil | op_value);
		case Prospero::StencilOp::kXnor: return ~(stencil ^ op_value);
		default: return stencil;
	}
}

// Vulkan has no operation on a second value and one reference per face, but a guest operation treats
// each bit on its own: it keeps, clears, sets or inverts it. A write mask cut to the bits that can
// change often leaves one host operation per outcome with the same result. Nothing when none does.
static std::optional<vk::StencilOpState>
SolveStencilState(vk::CompareOp compare, const std::array<uint8_t, 3>& operations,
                  const std::array<bool, 3>& reachable, uint8_t op_value,
                  const vk::StencilOpState& state) {
	const auto test_value   = static_cast<uint8_t>(state.reference);
	const auto compare_mask = static_cast<uint8_t>(state.compareMask);
	const auto write_mask   = static_cast<uint8_t>(state.writeMask);
	// Per outcome, the bits each host operation gives the guest result for.
	struct Outcome {
		std::optional<vk::StencilOp> count;
		uint8_t                      keep = 0xff, zero = 0xff, one = 0xff, invert = 0xff;
	};
	std::array<Outcome, 3> outcomes {};
	uint8_t                written = 0;
	for (size_t i = 0; i < outcomes.size(); i++) {
		if (!reachable[i]) {
			continue;
		}
		const auto operation = static_cast<Prospero::StencilOp>(operations[i]);
		auto&      outcome   = outcomes[i];
		switch (operation) {
			case Prospero::StencilOp::kAddClamp:
				outcome.count = vk::StencilOp::eIncrementAndClamp;
				break;
			case Prospero::StencilOp::kSubClamp:
				outcome.count = vk::StencilOp::eDecrementAndClamp;
				break;
			case Prospero::StencilOp::kAddWrap:
				outcome.count = vk::StencilOp::eIncrementAndWrap;
				break;
			case Prospero::StencilOp::kSubWrap:
				outcome.count = vk::StencilOp::eDecrementAndWrap;
				break;
			default: break;
		}
		if (outcome.count) {
			written = write_mask;
			continue;
		}
		// Where the comparison leaves one possible stencil value, the compared bits are known.
		const bool    equal = compare == (i == 0 ? vk::CompareOp::eNotEqual : vk::CompareOp::eEqual);
		const uint8_t known = equal ? compare_mask : 0;
		const uint8_t clear_possible = ~(known & test_value);
		const uint8_t set_possible   = ~(known & ~test_value);
		const uint8_t from_clear     = StencilResult(operation, 0x00, test_value, op_value);
		const uint8_t from_set       = StencilResult(operation, 0xff, test_value, op_value);
		outcome.keep   = ~((clear_possible & from_clear) | (set_possible & ~from_set));
		outcome.zero   = ~((clear_possible & from_clear) | (set_possible & from_set));
		outcome.one    = ~((clear_possible & ~from_clear) | (set_possible & ~from_set));
		outcome.invert = ~((clear_possible & ~from_clear) | (set_possible & from_set));
		written |= write_mask & ~outcome.keep;
	}
	const bool compares  = compare != vk::CompareOp::eAlways && compare != vk::CompareOp::eNever;
	uint8_t    fixed     = compares ? compare_mask : 0;
	uint8_t    reference = test_value;
	std::array<vk::StencilOp, 3> converted {};
	for (size_t i = 0; i < outcomes.size(); i++) {
		const auto& outcome = outcomes[i];
		if (outcome.count) {
			converted[i] = *outcome.count;
		} else if ((write_mask & ~outcome.keep) == 0) {
			converted[i] = vk::StencilOp::eKeep;
		} else if ((written & ~outcome.zero) == 0) {
			converted[i] = vk::StencilOp::eZero;
		} else if ((written & ~outcome.invert) == 0) {
			converted[i] = vk::StencilOp::eInvert;
		} else if ((written & ~(outcome.zero | outcome.one)) == 0 &&
		           ((reference ^ outcome.one) & written & fixed) == 0) {
			converted[i] = vk::StencilOp::eReplace;
			reference    = (reference & ~written) | (outcome.one & written);
			fixed |= written;
		} else {
			return std::nullopt;
		}
	}
	return vk::StencilOpState {converted[0], converted[1], converted[2], compare, compare_mask,
	                           written, reference};
}

static vk::StencilOpState ConvertStencilState(uint8_t                       compare,
                                              const std::array<uint8_t, 3>& operations,
                                              uint8_t op_value, ShaderStencilExport stencil_export,
                                              bool depth_can_pass, bool depth_can_fail,
                                              const vk::StencilOpState& state) {
	const auto test_value = state.reference;
	auto reference       = test_value;
	auto required_bits   = state.compareMask;
	if (compare == static_cast<uint8_t>(vk::CompareOp::eAlways) ||
	    compare == static_cast<uint8_t>(vk::CompareOp::eNever)) {
		required_bits = 0;
	}
	const bool stencil_can_pass = compare != static_cast<uint8_t>(vk::CompareOp::eNever);
	const std::array<bool, 3> reachable {compare != static_cast<uint8_t>(vk::CompareOp::eAlways),
	                                     stencil_can_pass && depth_can_pass,
	                                     stencil_can_pass && depth_can_fail};
	bool                      exact = true;
	std::array<vk::StencilOp, 3> converted {};
	for (size_t i = 0; i < operations.size(); i++) {
		// An unreachable stencil outcome imposes no replacement-reference constraint.
		if (!reachable[i]) {
			converted[i] = vk::StencilOp::eKeep;
			continue;
		}
		const auto operation =
		    ConvertStencilOp(operations[i], state.writeMask, op_value, stencil_export);
		exact &= operation.has_value();
		converted[i] = operation.value_or(vk::StencilOp::eKeep);
		if (converted[i] != vk::StencilOp::eReplace) {
			continue;
		}
		auto replacement = test_value;
		if (static_cast<Prospero::StencilOp>(operations[i]) == Prospero::StencilOp::kReplaceOp) {
			replacement = op_value;
		}
		if (((reference ^ replacement) & required_bits & state.writeMask) != 0) {
			exact        = false;
			converted[i] = vk::StencilOp::eKeep;
			continue;
		}
		// Vulkan shares one reference between comparison and every replacement on this face.
		reference = (reference & ~state.writeMask) | (replacement & state.writeMask);
		required_bits |= state.writeMask;
	}
	if (!exact) {
		// An exported value is known to the shader only.
		if (stencil_export == ShaderStencilExport::None) {
			if (const auto solved = SolveStencilState(static_cast<vk::CompareOp>(compare), operations,
			                                          reachable, op_value, state)) {
				return *solved;
			}
		}
		// The stencil test stays right, so this draw covers the right pixels.
		static std::atomic<uint32_t> draws {0};
		if (const auto count = CountDraw(draws)) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Warning: stencil writes the host cannot express are dropped (compare {}, operations "
			    "{}/{}/{}, compare mask 0x{:02x}, write mask 0x{:02x}, operation value 0x{:02x}, test "
			    "value 0x{:02x}, {} times so far).\n",
			    compare, operations[0], operations[1], operations[2], state.compareMask,
			    state.writeMask, op_value, test_value, count));
		}
	}
	return {converted[0], converted[1], converted[2], static_cast<vk::CompareOp>(compare),
	        state.compareMask, state.writeMask, reference};
}

[[nodiscard]] static vk::Format ResolveHostDepthAttachmentFormat(const CommandBuffer&     buffer,
                                                                 const DepthFormatPolicy& policy,
                                                                 bool     has_stencil,
                                                                 uint32_t samples) {
	auto&      graphics         = buffer.GetGraphics();
	const auto required_samples = vulkan_sample_count(samples);
	const auto supports         = [&](vk::Format format) {
		vk::ImageFormatProperties properties {};
		return format != vk::Format::eUndefined &&
		       graphics.GetImageFormatProperties(
		           format, vk::ImageType::e2D, vk::ImageTiling::eOptimal, DepthTargetImageUsage(),
		           vk::ImageCreateFlags {}, &properties) == vk::Result::eSuccess &&
		       static_cast<bool>(properties.sampleCounts & required_samples);
	};
	if (!has_stencil) {
		return supports(policy.depth_attachment_format) ? policy.depth_attachment_format
		                                                : vk::Format::eUndefined;
	}
	for (const auto format: policy.stencil_attachment_formats) {
		if (supports(format)) {
			return format;
		}
	}
	return vk::Format::eUndefined;
}

static TextureCache::ImageDesc MakeDepthTargetDesc(const CommandBuffer& buffer,
                                                  const HW::DepthRenderTarget& z,
                                                  bool write_buffer = false) {
	const bool has_depth     = z.z_info.format != Prospero::DepthFormat::kInvalid;
	const bool has_stencil = z.stencil_info.format != Prospero::StencilFormat::kInvalid;
	const auto depth_address = write_buffer ? z.z_write_base_addr : z.z_read_base_addr;
	const auto stencil_address =
	    write_buffer ? z.stencil_write_base_addr : z.stencil_read_base_addr;
	if (!z.z_info.HasValidTextureCompatibility() ||
	    !z.stencil_info.HasValidTextureCompatibility()) {
		DepthFatal("invalid PS5 depth texture-compatibility encoding");
	}
	const bool has_htile = z.z_info.htile_acceleration;
	// The shading rates live in HTile, which no host pass reads: every draw is shaded at full rate.
	if ((z.shading_rate_encoding > 1 || (z.shading_rate_encoding != 0 && !has_htile)) &&
	    Common::GuestMemory::base == 0) {
		static std::atomic_flag warned = ATOMIC_FLAG_INIT;
		if (!warned.test_and_set(std::memory_order_relaxed)) {
			std::printf("Warning: depth shading rate encoding %u (htile=%d) is ignored: drawing at full rate\n",
			            z.shading_rate_encoding, has_htile);
		}
	}
	const auto samples   = render_sample_count(z.z_info.num_samples);
	if (samples == 0) {
		DepthFatal("unsupported depth fragment count: %u", z.z_info.num_samples);
	}
	if (z.depth_view.slice_start > z.depth_view.slice_max) {
		DepthFatal("invalid depth view: base=%u last=%u", z.depth_view.slice_start,
		           z.depth_view.slice_max);
	}
	const auto view = ResolveTargetViewInfo(z.depth_view.slice_start, z.depth_view.slice_max);
	// EXPCLEAR permits an HTile acceleration state; the host attachment is already expanded.
	if (z.z_info.max_mip_level != 0 || (Common::GuestMemory::base != 0 && z.shading_rate_encoding != 0 &&
	                                      (z.shading_rate_encoding > 1 || !has_htile)) ||
	    (has_depth && (depth_address == 0 || (depth_address & 0xffffu) != 0))) {
		DepthFatal("unsupported depth register state");
	}
	if (has_stencil) {
		if (z.stencil_info.format != Prospero::StencilFormat::k8UInt || stencil_address == 0 ||
		    (stencil_address & 0xffffu) != 0) {
			DepthFatal("unsupported stencil attachment state");
		}
	}
	if (has_htile) {
		if (z.htile_data_base_addr == 0 || (z.htile_data_base_addr & 0x7fffu) != 0) {
			DepthFatal("invalid HTile metadata address");
		}
	}
	if (!z.size.valid) {
		DepthFatal("missing depth extent");
	}
	// With a single level, the selected mip is a surface of that mip's extent at the base address.
	const auto     mip    = z.depth_view.current_mip_level;
	const uint32_t width  = std::max((static_cast<uint32_t>(z.size.x_max) + 1u) >> mip, 1u);
	const uint32_t height = std::max((static_cast<uint32_t>(z.size.y_max) + 1u) >> mip, 1u);
	if (width > 16384 || height > 16384) {
		DepthFatal("invalid depth extent");
	}
	const auto* policy = FindDepthFormatPolicy(z.z_info.format);
	if (policy == nullptr) {
		DepthFatal("unsupported depth/stencil format pair");
	}
	const auto ideal_format = DepthAttachmentFormat(*policy, has_stencil);
	const auto format = ResolveHostDepthAttachmentFormat(buffer, *policy, has_stencil, samples);
	if (format == vk::Format::eUndefined) {
		DepthFatal("no host depth/stencil format supports required usage for %s",
		           vk::to_string(ideal_format).c_str());
	}
	const auto     guest_format = policy->guest_format;
	const uint32_t bytes        = policy->bytes_per_element;
	const auto     pitch        = TileGetRenderTargetPitch(width, bytes, z.z_info.num_samples);
	TileSizeAlign depth_size {};
	TileSizeAlign stencil_size {};
	TileSizeAlign htile_size {};
	if (!TileGetDepthSize(width, height, z.z_info.format, z.stencil_info.format, has_htile,
	                      stencil_size, htile_size, depth_size, z.z_info.num_samples)) {
		DepthFatal("unsupported depth/stencil/HTile footprint");
	}
	const uint64_t          layers = view.image_layers;
	TextureCache::ImageDesc desc {};
	desc.type = TextureCache::BindingType::DepthTarget;
	if (has_stencil) desc.info.stencil = {stencil_address, stencil_size.size * layers};
	desc.info.data =
	    has_depth ? GuestRange {depth_address, depth_size.size * layers} : desc.info.stencil;
	if (has_htile) {
		desc.info.metadata.range = {z.htile_data_base_addr, htile_size.size * layers};
		desc.info.metadata.kind  = ImageMetadataKind::Htile;
		desc.info.metadata.stencil_compressed =
		    has_stencil && !z.stencil_info.htile_stencil_disabled;
	}
	desc.info.pixel_format    = format;
	desc.info.guest_format    = guest_format;
	desc.info.type            = Prospero::ImageType::kColor2D;
	desc.info.extent          = {width, height, 1};
	desc.info.resources       = {1, view.image_layers};
	desc.info.pitch           = pitch;
	desc.info.bytes_per_block = bytes;
	desc.info.samples         = samples;
	desc.info.tile_mode       = Prospero::TileMode::kDepth;
	desc.info.UpdateSize();
	desc.view_info.format = format;
	desc.view_info.type =
	    view.layer_count == 1 ? vk::ImageViewType::e2D : vk::ImageViewType::e2DArray;
	desc.view_info.aspect      = ImageAspectMask(format);
	desc.view_info.base_level  = 0;
	desc.view_info.level_count = 1;
	desc.view_info.base_layer  = view.base_layer;
	desc.view_info.layer_count = view.layer_count;
	desc.view_info.usage       = vk::ImageUsageFlagBits::eDepthStencilAttachment;
	return desc;
}

// Z-only HTile encoding shared with AMD's HTILE_Z_CLEAR_REG / HTILE_Z_UNCOMPRESSED.
GuestHtileZ DecodeGuestHtileZ(std::span<const uint32_t> words, float clear, [[maybe_unused]] bool z_order_64k) noexcept {
	if (words.empty()) return GuestHtileZ::Refused;
	const auto first = words.front();
	bool fast_clear = first == 0xfffffff0u && clear == 1.0f;
#if defined(KYTY_FEX_GUEST)
	// A Z-only clear to +0 has ZMask, ZMin and ZMax all zero; the clear is then staged as kDepth.
	fast_clear |= z_order_64k && first == 0 && std::bit_cast<uint32_t>(clear) == 0;
#endif
	if (first != GuestHtileZExpandedWord && !fast_clear) return GuestHtileZ::Refused;
	if (!std::ranges::all_of(words, [first](uint32_t word) { return word == first; })) return GuestHtileZ::Refused;
	return fast_clear ? GuestHtileZ::Clear : GuestHtileZ::Expanded;
}

static bool GuestDepthHtileSupported(const HW::Context& context) noexcept {
	const auto& z=context.GetDepthRenderTarget();
	const auto& rc=context.GetRenderControl();
	const auto& force=context.GetDepthRenderOverride();
	const auto& dc=context.GetDepthControl();
	const bool no_stencil=z.stencil_info.format==Prospero::StencilFormat::kInvalid &&
	                      z.stencil_read_base_addr==0 && z.stencil_write_base_addr==0 &&
	                      !dc.stencil_enable && !rc.stencil_clear_enable && !rc.copy_stencil_to_color;
	return z.z_info.htile_acceleration && z.z_info.format==Prospero::DepthFormat::kZ32F &&
	       (z.stencil_info.format==Prospero::StencilFormat::k8UInt || no_stencil) && z.stencil_info.htile_stencil_disabled &&
	       z.z_info.num_samples==0 && z.depth_view.slice_start==z.depth_view.slice_max &&
	       (z.depth_view.slice_start==0 || (no_stencil && z.depth_view.slice_start==1)) &&
	       z.depth_view.current_mip_level==0 && z.z_info.max_mip_level==0 && z.shading_rate_encoding==0 &&
	       !z.z_info.expclear_enabled && !z.stencil_info.expclear_enabled && !rc.resummarize_enable &&
	       z.z_info.texture_compatibility==Prospero::TextureCompatiblePlaneCompression::kDisable &&
	       z.stencil_info.texture_compatibility==Prospero::TextureCompatibleStencil::kDisable &&
	       !force.force_z_valid && !force.force_z_dirty && !force.force_stencil_valid && !force.force_stencil_dirty &&
	       !rc.depth_clear_enable;
}

// The planes a draw touches: ResolveRenderDepthTarget binds a depth target only for these.
static std::pair<bool, bool> DepthStencilActive(const HW::Context& hw) noexcept {
	const auto& z  = hw.GetDepthRenderTarget();
	const auto& rc = hw.GetRenderControl();
	const auto& dc = hw.GetDepthControl();
	// With HTile, DEPTH_COMPRESS_DISABLE expands touched tiles even with depth/stencil tests off.
	// A title that fast-clears HTile each frame, runs this pass, then samples the depth as raw memory.
	// Unbound, the clear never lands: NaN depth makes one compute pass ~95 ms (60 -> 10 fps).
	const bool depth_active =
	    z.z_info.format != Prospero::DepthFormat::kInvalid &&
	    (dc.z_enable || dc.depth_bounds_enable || rc.depth_clear_enable || rc.copy_depth_to_color ||
		 (rc.depth_compress_disable && z.z_info.htile_acceleration));
	const bool stencil_active = z.stencil_info.format != Prospero::StencilFormat::kInvalid &&
	                            (dc.stencil_enable || rc.stencil_clear_enable || rc.copy_stencil_to_color);
	return {depth_active, stencil_active};
}

// Biased draws lease each plane before using its backing.
const char* GuestDepthTargetReason(const HW::Context& context) noexcept {
	const auto& z = context.GetDepthRenderTarget();
	const auto& rc = context.GetRenderControl();
	const auto& dc = context.GetDepthControl();
	if (rc.copy_depth_to_color || rc.copy_stencil_to_color) return "depth_copy";
	if (z.z_info.htile_acceleration) {
		// HTile-compressed stencil bytes cannot be loaded as raw plane values.
		if (z.stencil_info.format != Prospero::StencilFormat::kInvalid &&
		    !z.stencil_info.htile_stencil_disabled) return "depth_htile_stencil";
		// Other HTile encodings remain closed when a draw consumes or changes depth.
		if ((dc.z_enable || rc.depth_clear_enable) && !GuestDepthHtileSupported(context)) return "depth_htile";
	}
	if (z.z_info.num_samples != 0) return "depth_msaa";
	// The macOS pipeline does not apply depth bounds.
	if (context.GetDepthControl().depth_bounds_enable) return "depth_bounds";
	return nullptr;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool RenderExecutor::ResolveRenderDepthTarget(CommandBuffer& buffer, RenderDepthInfo& r,
                                              TextureCache::FindImageMemo* memo, bool prepare_only) {
	KYTY_PROFILER_FUNCTION();
	r.left_out              = false;
	const auto& hw          = buffer.GetRegisters();
	const auto& z           = hw.GetDepthRenderTarget();
	const auto& rc          = hw.GetRenderControl();
	const auto& dc          = hw.GetDepthControl();
	const auto& sc          = hw.GetStencilControl();
	const auto& sm          = hw.GetStencilMask();
	const bool  has_depth   = z.z_info.format != Prospero::DepthFormat::kInvalid;
	const bool  has_stencil = z.stencil_info.format != Prospero::StencilFormat::kInvalid;
	const auto [depth_active, stencil_active] = DepthStencilActive(hw);
	if (!depth_active && !stencil_active) {
		return true;
	}
	if (Common::GuestMemory::base != 0) {
		if (m_guest_draw_resources == nullptr) EXIT("GUEST_DRAW_REFUSED phase=depth_scope\n");
		if (const auto* why = GuestDepthTargetReason(hw)) {
			EXIT("GUEST_DRAW_REFUSED phase=%s zfmt=%u sfmt=%u htile=%u htile_stencil_disabled=%u samples=%u slices=%u-%u size=%ux%u z=%u zwrite=%u stencil=%u bounds=%u dclear=%u sclear=%u copy=%u/%u zread=%llx zwritebase=%llx sread=%llx swrite=%llx htilebase=%llx write_disable=%u/%u\n",
			     why, unsigned(z.z_info.format), unsigned(z.stencil_info.format), unsigned(z.z_info.htile_acceleration), unsigned(z.stencil_info.htile_stencil_disabled), z.z_info.num_samples, z.depth_view.slice_start, z.depth_view.slice_max, unsigned(z.size.x_max) + 1u, unsigned(z.size.y_max) + 1u, unsigned(dc.z_enable), unsigned(dc.z_write_enable), unsigned(dc.stencil_enable), unsigned(dc.depth_bounds_enable), unsigned(rc.depth_clear_enable), unsigned(rc.stencil_clear_enable), unsigned(rc.copy_depth_to_color), unsigned(rc.copy_stencil_to_color),
			     static_cast<unsigned long long>(z.z_read_base_addr), static_cast<unsigned long long>(z.z_write_base_addr), static_cast<unsigned long long>(z.stencil_read_base_addr), static_cast<unsigned long long>(z.stencil_write_base_addr), static_cast<unsigned long long>(z.htile_data_base_addr), unsigned(z.depth_view.depth_write_disable), unsigned(z.depth_view.stencil_write_disable));
		}
	}
	if (dc.zfunc > static_cast<uint8_t>(vk::CompareOp::eAlways)) {
		DepthFatal("unsupported depth register state");
	}
	// The host reads and writes one attachment. Separate guest planes matter only to a draw that
	// writes; one that reads neither plane can bind the written ones.
	const bool expands       = rc.depth_compress_disable || rc.stencil_compress_disable;
	const bool depth_split   = has_depth && z.z_write_base_addr != z.z_read_base_addr;
	const bool stencil_split = has_stencil && z.stencil_write_base_addr != z.stencil_read_base_addr;
	const bool depth_writes =
	    has_depth && !z.depth_view.depth_write_disable &&
	    (rc.depth_clear_enable || (dc.z_enable && dc.z_write_enable) || expands);
	const bool stencil_writes = has_stencil && !z.depth_view.stencil_write_disable &&
	                            (rc.stencil_clear_enable || dc.stencil_enable || expands);
	const bool split_writes = (depth_split && depth_writes) || (stencil_split && stencil_writes);
	const bool only_writes =
	    !dc.stencil_enable && !dc.depth_bounds_enable && !expands &&
	    (!dc.z_enable || dc.zfunc == static_cast<uint8_t>(vk::CompareOp::eAlways)) &&
	    (!depth_split || depth_writes) && (!stencil_split || stencil_writes);
	if (rc.copy_stencil_to_color || (split_writes && !only_writes)) {
		static std::atomic<uint32_t> draws {0};
		if (const auto count = CountDraw(draws)) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Warning: draws with a depth state the host cannot express are left out (stencil to "
			    "color copy {}, depth read 0x{:x} write 0x{:x}, stencil read 0x{:x} write 0x{:x}, "
			    "depth test {} function {} write {}, stencil test {}, {} draws so far).\n",
			    rc.copy_stencil_to_color, z.z_read_base_addr, z.z_write_base_addr,
			    z.stencil_read_base_addr, z.stencil_write_base_addr, dc.z_enable, dc.zfunc,
			    dc.z_write_enable, dc.stencil_enable, count));
		}
		r.left_out = true;
		return true;
	}
	if (rc.copy_depth_to_color &&
	    (z.z_info.num_samples != 0 || rc.copy_sample != 0 ||
	     z.z_info.format != Prospero::DepthFormat::kZ32F ||
	     dc.z_enable || dc.z_write_enable || dc.depth_bounds_enable || dc.stencil_enable ||
	     rc.depth_clear_enable || rc.stencil_clear_enable)) {
		DepthFatal("unsupported depth-to-color copy state");
	}
	r.desc = MakeDepthTargetDesc(buffer, z, split_writes);
	const auto htile=r.desc.info.metadata.range;
	const bool guest_htile=Common::GuestMemory::base && GuestDepthHtileSupported(hw);
	r.guest_htile_enabled=z.z_info.htile_acceleration;
	if (Common::GuestMemory::base != 0) r.desc.info.metadata = {};
	r.depth_clear_enable      = has_depth && rc.depth_clear_enable;
	r.depth_clear_value       = hw.GetDepthClearValue();
	r.depth_test_enable       = has_depth && dc.z_enable;
	r.depth_write_enable      = r.depth_test_enable && dc.z_write_enable &&
	                            !z.depth_view.depth_write_disable && !r.depth_clear_enable;
	r.depth_compare_op        = static_cast<vk::CompareOp>(dc.zfunc);

	r.depth_bounds_test_enable = has_depth && dc.depth_bounds_enable;

	r.stencil_clear_enable =
	    has_stencil && rc.stencil_clear_enable && !z.depth_view.stencil_write_disable;
	r.stencil_clear_value = hw.GetStencilClearValue();
	r.stencil_test_enable = has_stencil && dc.stencil_enable;
	if (r.stencil_test_enable) {
		const bool stencil_ops_disabled =
		    rc.stencil_clear_enable || z.depth_view.stencil_write_disable;
		const uint8_t front_write_mask = stencil_ops_disabled ? 0 : sm.stencil_writemask;
		const uint8_t back_write_mask  = stencil_ops_disabled ? 0 : sm.stencil_writemask_bf;
		if (dc.stencilfunc > static_cast<uint8_t>(vk::CompareOp::eAlways) ||
		    (dc.backface_enable &&
		     dc.stencilfunc_bf > static_cast<uint8_t>(vk::CompareOp::eAlways))) {
			DepthFatal("unsupported stencil compare state");
		}
		const auto stencil_export =
		    ResolveStencilExport(hw, buffer.GetGraphics().stencil_export_enabled);
		const bool depth_can_pass =
		    !r.depth_test_enable || r.depth_compare_op != vk::CompareOp::eNever;
		const bool depth_can_fail =
		    r.depth_test_enable && r.depth_compare_op != vk::CompareOp::eAlways;
		r.stencil_front = ConvertStencilState(dc.stencilfunc,
		                                      {sc.stencil_fail, sc.stencil_zpass, sc.stencil_zfail},
		                                      sm.stencil_opval, stencil_export, depth_can_pass,
		                                      depth_can_fail,
		                                      {.compareMask = sm.stencil_mask,
		                                       .writeMask   = front_write_mask,
		                                       .reference   = sm.stencil_testval});
		if (dc.backface_enable) {
			r.stencil_back = ConvertStencilState(
			    dc.stencilfunc_bf, {sc.stencil_fail_bf, sc.stencil_zpass_bf, sc.stencil_zfail_bf},
			    sm.stencil_opval_bf, stencil_export, depth_can_pass, depth_can_fail,
			    {.compareMask = sm.stencil_mask_bf,
			     .writeMask   = back_write_mask,
			     .reference   = sm.stencil_testval_bf});
		} else {
			r.stencil_back = r.stencil_front;
		}
	}
	if (Common::GuestMemory::base != 0) {
		const std::array<GuestRange, 2> planes {r.desc.info.data, r.desc.info.stencil};
		const auto owned = std::span(planes).first(r.desc.info.HasStencil() ? 2 : 1);
		if (prepare_only) {
			const size_t depth_leases=m_guest_draw_resources->size();
			for (const auto& data: owned) {
				const auto overlaps = [&](const LibKernel::Memory::DirectCpuLease& lease) { return lease.GuestAddress() < data.End() && data.address < lease.GuestAddress() + lease.Width(); };
				if (std::ranges::any_of(*m_guest_draw_resources, overlaps)) EXIT("GUEST_DRAW_REFUSED phase=depth_overlap address=%llx\n", static_cast<unsigned long long>(data.address));
				LibKernel::Memory::DirectCpuLease lease;
				LibKernel::Memory::GpuCodeRefusal refusal {};
				const auto status = [&] {
					auto status = LibKernel::Memory::AcquireDirectGpuDrawWriteSpan(data.address, data.size, lease);
					if (status == LibKernel::Memory::DirectCpuStatus::Ready) status = LibKernel::Memory::PrepareDirectCpu(lease);
					return status;
				}();
				if (status == LibKernel::Memory::DirectCpuStatus::RetryMutation || status == LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
					RecordGuestDrawSuspension("depth_target",status,refusal.site ? refusal.site : "depth_ownership");
					return false;
				}
				if (status != LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=depth_ownership status=%u address=%llx size=%llx\n", unsigned(status), static_cast<unsigned long long>(data.address), static_cast<unsigned long long>(data.size));
				m_guest_draw_resources->push_back(std::move(lease));
			}
			// A lease rejects physical overlap with any other target, even for untouched HTile.
			if (!htile.Empty()) {
				if (std::ranges::any_of(owned, [&](const GuestRange& plane) { return htile.address < plane.End() && plane.address < htile.End(); })) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_overlap htile=%llx+%llx\n", static_cast<unsigned long long>(htile.address), static_cast<unsigned long long>(htile.size));
				LibKernel::Memory::DirectCpuLease probe;
				const auto status = LibKernel::Memory::AcquireDirectGpuDrawWriteSpan(htile.address, htile.size, probe);
				if (status == LibKernel::Memory::DirectCpuStatus::RetryMutation || status == LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
					RecordGuestDrawSuspension("depth_target",status,"depth_htile_overlap");
					return false;
				}
				if (status != LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_overlap status=%u htile=%llx+%llx\n", unsigned(status), static_cast<unsigned long long>(htile.address), static_cast<unsigned long long>(htile.size));
				if (guest_htile) {
					using namespace LibKernel::Memory;
					// Each lease is already individually bounded. Apply the transfer's aggregate limit before staging.
					if (planes[0].size+planes[1].size+htile.size>DirectGpuResourceSpanLimit) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_span extent=%ux%u z=%llx s8=%llx htile=%llx+%llx\n",
					    unsigned(r.desc.info.extent.width),unsigned(r.desc.info.extent.height),static_cast<unsigned long long>(planes[0].size),static_cast<unsigned long long>(planes[1].size),
					    static_cast<unsigned long long>(htile.address),static_cast<unsigned long long>(htile.size));
					GpuCodeRefusal refusal {};
					const auto prepared=[&] {
						return PrepareDirectCpu(probe);
					}();
					if (prepared == DirectCpuStatus::RetryMutation || prepared == DirectCpuStatus::RetryAuthority) {
						RecordGuestDrawSuspension("depth_target",prepared,refusal.site ? refusal.site : "depth_htile_prepare");
						return false;
					}
					if (prepared!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_prepare status=%u\n",unsigned(prepared));
					m_guest_draw_resources->push_back(std::move(probe));
					const auto leases=std::span(*m_guest_draw_resources).subspan(depth_leases);
					EXIT_IF(leases.size()!=owned.size()+1);
					auto& attachments=m_guest_htile_attachments;
					attachments={};
					auto active=std::span(attachments).first(leases.size());
					for (size_t i=0;i<owned.size();++i) {
						auto& bytes=m_guest_depth_bytes[i];
						bytes.resize(leases[i].Width());
						active[i]={&leases[i],bytes,{}};
					}
					auto& words=m_guest_htile_words;
					words.resize(htile.size/sizeof(uint32_t));
					active.back()={&leases.back(),{reinterpret_cast<uint8_t*>(words.data()),htile.size},{}};
					auto& scheduler=m_context.GetCommandScheduler();
					const auto tick=scheduler.CurrentTick();
					m_context.WaitGuestScopeTick(tick,"draw_htile_capture");
					scheduler.PopPendingOperations();
					// The capture takes the attachments with a before.
					std::array<DirectGpuDrawAttachment,3> captured_attachments{};
					size_t captured_count=0;
					for (const auto& attachment:active) if (!attachment.before.empty()) captured_attachments[captured_count++]=attachment;
					const auto captured=CaptureDirectGpuDrawAttachments(std::span(captured_attachments).first(captured_count));
					if (captured == DirectCpuStatus::RetryMutation || captured == DirectCpuStatus::RetryAuthority) {
						RecordGuestDrawSuspension("depth_target",captured,"depth_htile_capture");
						return false;
					}
					if (captured!=DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_capture status=%u\n",unsigned(captured));
					const auto slice=r.desc.view_info.base_layer;
					const auto keys=GuestHtileLastSlice(std::span(words),slice);
#if defined(KYTY_FEX_GUEST)
					const unsigned sw_mode=z.z_info.sw_mode;
#else
					const unsigned sw_mode=GuestDepthSwizzleZ64K+1; // not decoded: never admits the +0 clear
#endif
					const auto encoding=DecodeGuestHtileZ(keys,r.depth_clear_value,sw_mode==GuestDepthSwizzleZ64K);
					if (encoding==GuestHtileZ::Refused) {
						const auto first = keys.empty() ? 0u : keys.front();
						const auto mismatch = std::ranges::find_if(keys, [first](uint32_t word) { return word != first; });
						EXIT("GUEST_DRAW_REFUSED phase=depth_htile_encoding slice=%u first=%08x clear=%g words=%zu mismatch_index=%zu mismatch_word=%08x sw_mode=%02x zfmt=%u sfmt=%u extent=%ux%u z=%llx+%llx htile=%llx+%llx\n",
						     slice, first, double(r.depth_clear_value), keys.size(), mismatch == keys.end() ? keys.size() : size_t(mismatch - keys.begin()), mismatch == keys.end() ? 0u : *mismatch,
						     sw_mode, unsigned(z.z_info.format), unsigned(z.stencil_info.format), unsigned(r.desc.info.extent.width), unsigned(r.desc.info.extent.height),
						     static_cast<unsigned long long>(planes[0].address), static_cast<unsigned long long>(planes[0].size),
						     static_cast<unsigned long long>(htile.address), static_cast<unsigned long long>(htile.size));
					}
					const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site,RefreshProf::DropHtile);
					for (const auto& lease:leases) {
						for (const auto& alias:lease.Aliases()) {
							m_context.GetTextureCache().UnmapMemory(alias.address,alias.size);
							m_context.GetBufferCache().RetireGuestDrawBacking(alias.address,alias.size);
						}
					}
					m_context.SetGuestDrawAttachmentSnapshots(active);
					m_guest_htile=htile;
					m_guest_htile_depth=r.desc.info.data.address;
					m_guest_htile_slice=slice;
					m_guest_htile_clear=encoding==GuestHtileZ::Clear;
					if (!stencil_active) m_guest_stencil_unwritten=r.desc.info.stencil.address;
				}
			}
			// Readback of a D32 plane can change values outside [0,1] or NaNs; skip unwritten planes.
			if (!r.depth_write_enable && !r.depth_clear_enable && !m_guest_htile_clear) m_guest_depth_unwritten=r.desc.info.data.address;
			return true;
		}
		if (guest_htile) {
			if (htile!=m_guest_htile || r.desc.info.data.address!=m_guest_htile_depth ||
			    r.desc.view_info.base_layer!=m_guest_htile_slice) EXIT("GUEST_DRAW_REFUSED phase=depth_htile_changed\n");
			r.guest_htile_clear=m_guest_htile_clear;
			if (r.guest_htile_clear) r.load_clear_aspects=vk::ImageAspectFlagBits::eDepth;
		}
		for (const auto& data: owned) if (std::ranges::none_of(*m_guest_draw_resources, [&](const auto& lease) { return lease.GuestAddress() == data.address && lease.Width() == data.size; })) EXIT("GUEST_DRAW_REFUSED phase=depth_changed address=%llx\n", static_cast<unsigned long long>(data.address));
	}
	auto& cache = m_context.GetTextureCache();
	{
		PerfStats::ScopedTimer find_timer(PerfStats::Counter::TgtFindNs, PerfStats::t_target_prof);
		r.image_id = cache.FindImage(r.desc, false, memo);
	}
	BindRenderTarget(r.image_id);
	return true;
}

bool RenderExecutor::DepthStencilCopy(CommandBuffer& buffer) {
	const auto& hw       = buffer.GetRegisters();
	const auto& z        = hw.GetDepthRenderTarget();
	const auto& override = hw.GetDepthRenderOverride();
	if (hw.GetColorControl().mode != 0) {
		return false;
	}
	const bool depth_copy = override.force_z_dirty && override.force_z_valid &&
	                        z.z_info.format != Prospero::DepthFormat::kInvalid &&
	                        z.z_read_base_addr != 0 && z.z_write_base_addr != 0 &&
	                        z.z_read_base_addr != z.z_write_base_addr;
	const bool stencil_copy = override.force_stencil_dirty && override.force_stencil_valid &&
	                          z.stencil_info.format != Prospero::StencilFormat::kInvalid &&
	                          z.stencil_read_base_addr != 0 && z.stencil_write_base_addr != 0 &&
	                          z.stencil_read_base_addr != z.stencil_write_base_addr;
	if (!depth_copy && !stencil_copy) {
		return false;
	}

	auto  read_desc  = MakeDepthTargetDesc(buffer, z);
	auto  write_desc = MakeDepthTargetDesc(buffer, z, true);
	auto& cache      = m_context.GetTextureCache();
	const auto read_id = cache.FindImage(read_desc);
	BindRenderTarget(read_id);
	const auto write_id = cache.FindImage(write_desc);
	BindRenderTarget(write_id);
	cache.UpdateImage(read_id);
	cache.UpdateImage(write_id);
	cache.MarkGpuWritten(write_id);
	auto& source      = cache.GetImage(read_id);
	auto& destination = cache.GetImage(write_id);
	EXIT_IF(read_id == write_id || source.backing.format != destination.backing.format);

	buffer.EndRendering();
	const auto command = buffer.Handle();

	const ImageSubresourceRange source_range {read_desc.view_info.base_level, 1,
	                                         read_desc.view_info.base_layer,
	                                         read_desc.view_info.layer_count};
	const ImageSubresourceRange destination_range {write_desc.view_info.base_level, 1,
	                                              write_desc.view_info.base_layer,
	                                              write_desc.view_info.layer_count};
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead,
	               source_range, command);
	destination.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite,
	                    destination_range, command);
	std::array<vk::ImageCopy, 2> regions {};
	uint32_t                   count = 0;
	for (const auto aspect: {vk::ImageAspectFlagBits::eDepth, vk::ImageAspectFlagBits::eStencil}) {
		if ((aspect == vk::ImageAspectFlagBits::eDepth && !depth_copy) ||
		    (aspect == vk::ImageAspectFlagBits::eStencil && !stencil_copy)) {
			continue;
		}
		auto& region = regions[count++];
		region.srcSubresource = {aspect, source_range.base_level, source_range.base_layer,
		                         source_range.layer_count};
		region.dstSubresource = {aspect, destination_range.base_level,
		                         destination_range.base_layer, destination_range.layer_count};
		region.extent = write_desc.info.extent;
	}
	destination.CopyRegions(source, std::span {regions.data(), count},
	                        m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::DeviceLocal),
	                        command);
	return true;
}

bool RenderDepthInfo::CanSampleGuestAttachment(bool expanded_htile) const {
	const auto& info = desc.info;
	const auto& view = desc.view_info;
	const bool plain_depth = !guest_htile_enabled && !info.HasStencil() &&
	                         info.pixel_format == vk::Format::eD32Sfloat;
	return (plain_depth || expanded_htile) && !AttachmentWriteAspects() &&
	       !load_clear_aspects && !guest_htile_clear && info.samples == 1 &&
	       view.base_level == 0 && view.level_count == 1 &&
	       view.base_layer == 0 && view.layer_count == 1;
}

vk::ImageAspectFlags RenderDepthInfo::AttachmentWriteAspects() const {
	const auto format = desc.view_info.format;
	if (format == vk::Format::eUndefined) {
		return {};
	}

	const auto           available = desc.view_info.aspect;
	vk::ImageAspectFlags writes = load_clear_aspects & available;
	if ((available & vk::ImageAspectFlagBits::eDepth) &&
	    depth_write_enable) {
		writes |= vk::ImageAspectFlagBits::eDepth;
	}
	if (!(available & vk::ImageAspectFlagBits::eStencil)) {
		return writes;
	}

	const auto face_writes = [&](const vk::StencilOpState& state) {
		if (state.writeMask == 0) {
			return false;
		}
		bool can_pass = state.compareOp != vk::CompareOp::eNever;
		bool can_fail = state.compareOp != vk::CompareOp::eAlways;
		if (state.compareMask == 0) {
			switch (state.compareOp) {
				case vk::CompareOp::eEqual:
				case vk::CompareOp::eLessOrEqual:
				case vk::CompareOp::eGreaterOrEqual:
				case vk::CompareOp::eAlways:
					can_pass = true;
					can_fail = false;
					break;
				case vk::CompareOp::eNever:
				case vk::CompareOp::eLess:
				case vk::CompareOp::eGreater:
				case vk::CompareOp::eNotEqual:
					can_pass = false;
					can_fail = true;
					break;
				default: break;
			}
		}
		const bool depth_pass = !depth_test_enable || depth_compare_op != vk::CompareOp::eNever;
		const bool depth_fail = depth_test_enable && depth_compare_op != vk::CompareOp::eAlways;
		return (can_fail && state.failOp != vk::StencilOp::eKeep) ||
		       (can_pass && depth_pass && state.passOp != vk::StencilOp::eKeep) ||
		       (can_pass && depth_fail && state.depthFailOp != vk::StencilOp::eKeep);
	};
	if (stencil_test_enable && (face_writes(stencil_front) || face_writes(stencil_back))) {
		writes |= vk::ImageAspectFlagBits::eStencil;
	}
	return writes;
}

} // namespace Libs::Graphics
