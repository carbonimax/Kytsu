#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DEPTHRENDERTARGET_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DEPTHRENDERTARGET_H_

#include "common/assert.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shader.h"

#include <cstdint>
#include <optional>
#include <span>

namespace Libs::Graphics {

namespace HW {
class Context;
}

enum class GuestHtileZ { Refused, Clear, Expanded };
inline constexpr uint32_t GuestHtileZExpandedWord = 0xfffc000fu;
// DB_Z_INFO.SW_MODE 64KB_Z_X: the only guest layout TileMode::kDepth stages.
inline constexpr uint32_t GuestDepthSwizzleZ64K = 0x18u;
// z_order_64k: the guest selected GuestDepthSwizzleZ64K; required for the +0 clear.
[[nodiscard]] GuestHtileZ DecodeGuestHtileZ(std::span<const uint32_t> words, float clear, bool z_order_64k = false) noexcept;

template <typename T>
[[nodiscard]] constexpr std::span<T> GuestHtileLastSlice(std::span<T> plane, uint32_t slice) noexcept {
	return slice<=1 && plane.size()%(slice+1)==0 ? plane.last(plane.size()/(slice+1)) : std::span<T>{};
}
struct RenderDepthInfo {
	// Discovery keeps guest image information but can remap the view into a larger cache image.
	TextureCache::ImageDesc     desc;
	bool                        depth_clear_enable       = false;
	bool                        guest_htile_clear        = false;
	bool                        guest_htile_enabled      = false;
	vk::ImageAspectFlags        load_clear_aspects;
	// Those of load_clear_aspects a register clears in clear_rect only, inside the pass (AcquireRenderTargets).
	vk::ImageAspectFlags        rect_clear_aspects;
	vk::Rect2D                  clear_rect;
	float                       depth_clear_value        = 0.0f;
	bool                        depth_test_enable        = false;
	// Effective draw writes; discovery applies test, target-write and clear controls.
	bool                        depth_write_enable       = false;
	vk::CompareOp               depth_compare_op         = vk::CompareOp::eNever;
	bool                        depth_bounds_test_enable = false;
	bool                        stencil_clear_enable     = false;
	uint8_t                     stencil_clear_value      = 0;
	bool                        stencil_test_enable      = false;
	vk::StencilOpState          stencil_front;
	vk::StencilOpState          stencil_back;
	ImageId                     image_id;
	// The host cannot express the depth state: the draw is left out.
	bool                        left_out                 = false;

	[[nodiscard]] vk::ImageAspectFlags AttachmentWriteAspects() const;
	[[nodiscard]] bool CanSampleGuestAttachment(bool expanded_htile) const;
};

[[nodiscard]] ShaderStencilExport ResolveStencilExport(const HW::Context& registers,
                                                       bool               supported);

inline vk::ImageAspectFlags DepthFeedbackAspects(vk::ImageAspectFlags draw_writes,
                                                 const ImageViewInfo& target,
                                                 const ImageViewInfo& sampled) {
	if (!ImageRangeOverlaps(target.base_level, target.level_count, sampled.base_level,
	                        sampled.level_count) ||
	    !ImageRangeOverlaps(target.base_layer, target.layer_count, sampled.base_layer,
	                        sampled.layer_count)) {
		return {};
	}
	return draw_writes & sampled.aspect;
}

inline vk::ImageAspectFlags DepthReadableAspects(vk::ImageLayout layout) {
	switch (layout) {
		case vk::ImageLayout::eDepthReadOnlyOptimal:
		case vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal:
			return vk::ImageAspectFlagBits::eDepth;
		case vk::ImageLayout::eStencilReadOnlyOptimal:
		case vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal:
			return vk::ImageAspectFlagBits::eStencil;
		case vk::ImageLayout::eDepthStencilReadOnlyOptimal:
		case vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT:
		case vk::ImageLayout::eGeneral:
			return vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
		default:
			return {};
	}
}

// Aspects a depth/stencil attachment layout lets the attachment write; nullopt for other layouts.
inline std::optional<vk::ImageAspectFlags> DepthAttachmentWritableAspects(vk::ImageLayout layout) {
	using enum vk::ImageAspectFlagBits;
	switch (layout) {
		case vk::ImageLayout::eDepthStencilAttachmentOptimal: return eDepth | eStencil;
		case vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal:
		case vk::ImageLayout::eStencilAttachmentOptimal: return vk::ImageAspectFlags {eStencil};
		case vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal:
		case vk::ImageLayout::eDepthAttachmentOptimal: return vk::ImageAspectFlags {eDepth};
		case vk::ImageLayout::eDepthStencilReadOnlyOptimal:
		case vk::ImageLayout::eDepthReadOnlyOptimal:
		case vk::ImageLayout::eStencilReadOnlyOptimal: return vk::ImageAspectFlags {};
		default: return std::nullopt;
	}
}

inline vk::ImageLayout depth_attachment_layout(const RenderDepthInfo& depth) {
	const auto available     = ImageAspectMask(depth.desc.view_info.format);
	const auto writes        = depth.AttachmentWriteAspects();
	const bool has_depth     = static_cast<bool>(available & vk::ImageAspectFlagBits::eDepth);
	const bool has_stencil   = static_cast<bool>(available & vk::ImageAspectFlagBits::eStencil);
	// The attachment layout must permit load clears as well as draw writes.
	const bool depth_write   = static_cast<bool>(writes & vk::ImageAspectFlagBits::eDepth);
	const bool stencil_write = static_cast<bool>(writes & vk::ImageAspectFlagBits::eStencil);
	if (!has_stencil) {
		return depth_write ? vk::ImageLayout::eDepthAttachmentOptimal
		                   : vk::ImageLayout::eDepthReadOnlyOptimal;
	}
	if (!has_depth) {
		return stencil_write ? vk::ImageLayout::eStencilAttachmentOptimal
		                     : vk::ImageLayout::eStencilReadOnlyOptimal;
	}
	if (depth_write && stencil_write) {
		return vk::ImageLayout::eDepthStencilAttachmentOptimal;
	}
	if (depth_write) {
		return vk::ImageLayout::eDepthAttachmentStencilReadOnlyOptimal;
	}
	if (stencil_write) {
		return vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal;
	}
	return vk::ImageLayout::eDepthStencilReadOnlyOptimal;
}

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DEPTHRENDERTARGET_H_
