#include <stdexcept>
#include <atomic>
#include <optional>
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"

#include "common/alignment.h"
#include "graphics/host_gpu/renderer/mipStats.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <limits>
#include <memory>
#include <tuple>
#include <mutex>
#include <set>
#include <span>
#include <vector>

namespace Libs::Graphics {

namespace {

using BindingKind = ShaderRecompiler::IR::DescriptorBindingKind;

// The shader whose images PrepareBindings resolves (0 elsewhere), for the S4 counter.
thread_local uint64_t t_binding_shader_hash = 0;

// shortcut: measurement only (KYTY_PERF_STATS=1), no behaviour change; remove once the
// depth-compare rule for color formats is decided. Every depth-compare bind counts; one that ends
// on a color image with a guest format outside DEPTH_FORMAT_POLICIES keeps a color view with a
// comparison sampler, which Vulkan leaves undefined. Logs each new (shader, guest format) pair
// of those, and the totals at each power of two of all depth-compare binds.
void NoteDepthCompareBind(Prospero::BufferFormat guest_format, vk::Format image_format,
                          bool color_image) {
	if (!PerfStats::Enabled()) {
		return;
	}
	static std::mutex                              mutex;
	static std::set<std::pair<uint64_t, uint32_t>> seen;
	static uint64_t                                binds = 0, outside = 0;
	const auto format = static_cast<uint32_t>(guest_format);
	const auto* policy = FindGuestDepthFormatPolicy(guest_format);
	const bool  hit    = color_image &&
	                 (policy == nullptr || policy->depth_attachment_format == vk::Format::eUndefined);
	std::lock_guard lock(mutex);
	++binds;
	if (hit) {
		++outside;
		if (seen.emplace(t_binding_shader_hash, format).second) {
			std::printf("PERF arifix-s4 shader=0x%016" PRIx64 " guest_format=%u image_format=%d\n",
			            t_binding_shader_hash, format, static_cast<int>(image_format));
		}
	}
	if (std::has_single_bit(binds)) {
		std::printf("PERF arifix-s4-seen compare_binds=%" PRIu64 " outside_table=%" PRIu64
		            " pairs=%zu\n",
		            binds, outside, seen.size());
	}
}

} // namespace

vk::DescriptorType NativeDescriptorType(BindingKind kind) {
	const auto image_class = ShaderRecompiler::IR::ImageBindingResourceClass(kind);
	if (image_class == ShaderRecompiler::IR::ImageResourceClass::Sampled) {
		return vk::DescriptorType::eSampledImage;
	}
	if (image_class == ShaderRecompiler::IR::ImageResourceClass::Storage) {
		return vk::DescriptorType::eStorageImage;
	}
	switch (kind) {
		case BindingKind::Samplers: return vk::DescriptorType::eSampler;
		case BindingKind::Buffers:
		case BindingKind::Gds:
		case BindingKind::BdaPagetable:
		case BindingKind::FaultBuffer:
		case BindingKind::FlattenedSrt:
		case BindingKind::ShaderData:
		case BindingKind::SharedMemory: return vk::DescriptorType::eStorageBuffer;
		case BindingKind::Count: EXIT("invalid native descriptor binding kind");
	}
	EXIT("invalid native descriptor binding kind");
}

vk::DescriptorImageInfo MakeImageInfo(const TextureBinding& texture, uint32_t element) {
	if (!texture.image_id) {
		EXIT_IF(texture.image_view != nullptr || !texture.mip_views.empty());
		return {nullptr, nullptr, vk::ImageLayout::eGeneral};
	}
	vk::ImageView view = nullptr;
	if (texture.mip_views.empty()) {
		if (element == 0u) {
			view = texture.image_view;
		}
	} else if (element < texture.mip_views.size()) {
		view = texture.mip_views[element];
		if (view == nullptr) {
			return {nullptr, nullptr, vk::ImageLayout::eGeneral};
		}
	}
	EXIT_IF(view == nullptr || texture.layout == vk::ImageLayout::eUndefined);
	return {nullptr, view, texture.layout};
}

static Prospero::ImageType TextureType(const ShaderTextureResource& descriptor) {
	const auto type = descriptor.Type();
	return type == Prospero::ImageType::kCube ? Prospero::ImageType::kColor2DArray : type;
}

// 1D textures are 2D images one texel high, so they share 2D surfaces at their address.
static Prospero::ImageType TextureBaseType(Prospero::ImageType type) {
	switch (type) {
		case Prospero::ImageType::kColor1D:
		case Prospero::ImageType::kColor1DArray:
		case Prospero::ImageType::kColor2DArray:
		case Prospero::ImageType::kColor2DMsaa:
		case Prospero::ImageType::kColor2DMsaaArray: return Prospero::ImageType::kColor2D;
		default: return type;
	}
}

static bool IsMultisampledTexture(Prospero::ImageType type) {
	return type == Prospero::ImageType::kColor2DMsaa ||
	       type == Prospero::ImageType::kColor2DMsaaArray;
}

static vk::DescriptorBufferInfo NativeUpload(RenderContext& context, std::span<const uint32_t> data);

static vk::DescriptorBufferInfo
NativeStorageBuffer(RenderContext& context, const PreparedBindings::BufferSource& source,
                    const ShaderRecompiler::IR::BufferResource& resource, uint32_t& buffer_offset,
                    std::unique_ptr<Buffer>* guest_snapshots, uint64_t& guest_snapshot_end,
                    const Buffer** obtained = nullptr) {
	buffer_offset = 0;

	const auto& [address, size, id] = source;
	const auto& graphics = context.GetGraphics();
	const auto  profile  = ShaderRecompiler::Spirv::Profile {
	     .storage_bounds = static_cast<ShaderRecompiler::Spirv::StorageBounds>(graphics.storage_bounds),
	     .storage_bounds_alignment = graphics.storage_bounds_alignment};
	const bool device_bounds = profile.storage_bounds == ShaderRecompiler::Spirv::StorageBounds::Device;
	// A base in guest page 0 is a null or garbage descriptor.
	if (address < BufferCache::CACHING_PAGESIZE || size == 0) {
		// Without shader checks only a null descriptor reads zero and drops writes.
		if (device_bounds) return {nullptr, 0, vk::WholeSize};
		return {context.GetBufferCache().GetBuffer(NULL_BUFFER_ID).Handle(), 0, 16};
	}
	const auto  alignment = graphics.StorageMinAlignment();
	if (size > graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange) {
		EXIT("storage buffer range is unsupported\n");
	}
	const LateRead::Scope late_read(LateRead::Site::Descriptor);
	const auto owner=context.GuestComputeOwner();
	if (owner && owner->StagesPm4Read(address,size)) {
		if (!resource.read || resource.written || resource.atomic) throw std::runtime_error("GUEST_GPU_REFUSED phase=pm4_buffer_access");
		auto* staged=context.GetBufferCache().StageGuestPm4Read(address,size);
		if (!staged) throw std::runtime_error("GUEST_GPU_REFUSED phase=pm4_buffer_snapshot");
		if (obtained != nullptr) *obtained=nullptr;
		return {staged->Handle(),0,ShaderRecompiler::Spirv::StorageDeviceRange(profile,size,resource.subword)};
	}
	if (owner && owner->StagesDrawPm4Buffer(address,size)) {
		using namespace LibKernel::Memory;
		std::array<uint32_t,DirectGpuDrawPm4BufferSize/sizeof(uint32_t)> words;
		if (!resource.read || resource.written || resource.atomic || size!=sizeof(words) || !owner->ContainsBacking(address,size) ||
		    owner->CopyBacking(address,{reinterpret_cast<uint8_t*>(words.data()),sizeof(words)})!=DirectCpuStatus::Ready)
			throw std::runtime_error("GUEST_DRAW_REFUSED phase=pm4_neighbor_read");
		const auto binding=NativeUpload(context,words);
		static std::atomic_flag logged=ATOMIC_FLAG_INIT;
		if (!logged.test_and_set(std::memory_order_relaxed))
			std::fprintf(stderr,"GUEST_DRAW_PM4_NEIGHBOR_STAGED address=%llx size=%llx\n",static_cast<unsigned long long>(address),static_cast<unsigned long long>(size));
		return binding;
	}
	auto& cache = context.GetBufferCache();
	const bool image_sync = resource.formatted || (resource.read && Config::SyncRawImageBuffersEnabled());
	Buffer* buffer = nullptr;
	uint64_t offset = 0;
	const bool plain_guest_read = guest_snapshots && owner && resource.read && !resource.written && !resource.atomic &&
	    !image_sync && !LateRead::Enabled() && !GpuCapture::Enabled();
	if (plain_guest_read) {
		const auto aligned_address=Common::AlignDown(address,alignment);
		const auto adjustment=address-aligned_address;
		const auto range=ShaderRecompiler::Spirv::StorageDeviceRange(profile,size+adjustment,resource.subword);
		if (range && adjustment<256 && size+adjustment<=graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange) {
			if (const auto* imported=cache.ImportGuestComputeRead(aligned_address,size+adjustment)) {
				if (obtained != nullptr) *obtained=nullptr;
				buffer_offset=static_cast<uint32_t>(adjustment);
				PerfStats::Add(PerfStats::Counter::GuestImportedReadBytes,size);
				return {imported->Handle(),imported->Offset(aligned_address),range};
			}
		}
	}
	// The packed snapshot starts at an aligned offset and contains no prefix bytes.
	if (plain_guest_read && address % alignment == 0 && owner->ContainsReadOnlyBacking(address,size)) {
		const auto capacity = cache.GetUtilityBuffer(MemoryUsage::Stream).Size();
		const auto start = Common::AlignUp(guest_snapshot_end, alignment);
		if (size <= capacity && start <= capacity - size) {
			if (!*guest_snapshots) {
				*guest_snapshots = std::make_unique<Buffer>(context.GetGraphics(), context.GetCommandScheduler(), MemoryUsage::Stream, 0, vk::BufferUsageFlagBits::eStorageBuffer, capacity);
			}
			auto& snapshots = **guest_snapshots;
			if (const auto mapped = snapshots.Mapped(); !mapped.empty()) {
				using Libs::LibKernel::Memory::DirectCpuStatus;
				if (owner->CopyBacking(address,mapped.subspan(start,size)) != DirectCpuStatus::Ready)
					throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=stream_snapshot");
				(void)EopAtGpu::OverlayPending(address, mapped.data()+start, size);
				snapshots.Flush(start,size);
				PerfStats::Add(PerfStats::Counter::GuestBufferStreamBytes, size);
				PerfStats::Add(PerfStats::Counter::GuestBufferStreamCopies, 1);
				buffer = &snapshots;
				offset = start;
				guest_snapshot_end = start + size;
			}
		}
	}
	if (buffer == nullptr) {
		std::tie(buffer, offset) = cache.ObtainBuffer(address, size, resource.written, image_sync, id);
	}
	if (obtained != nullptr) {
		*obtained = guest_snapshots && buffer == guest_snapshots->get() ? nullptr : buffer;
	}
	const auto aligned_offset = Common::AlignDown(offset, alignment);
	const auto adjustment     = offset - aligned_offset;
	const auto max_range      = graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange;
	if (adjustment >= 256 || size > max_range - adjustment) {
		EXIT("storage buffer offset adjustment is unsupported\n");
	}
	buffer_offset = static_cast<uint32_t>(adjustment);
	// The shader still compares against size + adjustment; see Spirv::StorageDeviceRange.
	const auto range = ShaderRecompiler::Spirv::StorageDeviceRange(profile, size + adjustment, resource.subword);
	const vk::DescriptorBufferInfo result = range == 0
	    ? vk::DescriptorBufferInfo {nullptr, 0, vk::WholeSize}
	    : vk::DescriptorBufferInfo {buffer->Handle(), aligned_offset, range};
	if (resource.written) {
		context.GetTextureCache().InvalidateMemoryFromGPU(address, size);
	}
	return result;
}

// Reserved T# fields must be zero; perf_mod only scales sampler state and the
// mip-stats counter only counts sampling.
static bool IsCanonicalTextureEncoding(const ShaderTextureResource& descriptor, bool r128) {
	constexpr uint32_t field1_reserved_mask = 1u << 29u;
	constexpr uint32_t field2_reserved_mask = 0x70003000u; // bit 31 is RESOURCE_LEVEL
	const uint32_t     field3_expected = descriptor.DstSelXYZW() |
	                                     (static_cast<uint32_t>(descriptor.BaseLevel()) << 12u) |
	                                     (static_cast<uint32_t>(descriptor.LastLevel()) << 16u) |
	                                     (static_cast<uint32_t>(descriptor.TileMode()) << 20u) |
	                                     (static_cast<uint32_t>(descriptor.Type()) << 28u);
	const uint32_t     field4_expected = descriptor.Depth() | (descriptor.BaseArray5() << 16u);
	const uint32_t     field5_expected = (static_cast<uint32_t>(descriptor.PerfMod5()) << 20u) |
	                                     (uint32_t {descriptor.MipStatsCntEn()} << 25u) |
	                                     (static_cast<uint32_t>(descriptor.MaxMip()) << 4u);
	if ((descriptor.fields[1] & field1_reserved_mask) != 0 ||
	    (descriptor.fields[2] & field2_reserved_mask) != 0 || descriptor.fields[3] != field3_expected) {
		return false;
	}
	if (r128) {
		return descriptor.fields[4] == 0 && descriptor.fields[5] == 0 && descriptor.fields[6] == 0 &&
		       descriptor.fields[7] == 0;
	}
	// ARRAY_PITCH acts on volumes only and MIN_LOD_WARN reports to the texture streamer. As for color
	// textures, CORNER_SAMPLE and PRT_DEFAULT_COLOR are not applied.
	constexpr uint32_t array_pitch_mask  = 0xfu;
	constexpr uint32_t min_lod_warn_mask = 0xfffu << 8u;
	constexpr uint32_t sampling_mask     = 1u << 23u | 1u << 26u;
	const uint32_t     field5_ignored =
	    min_lod_warn_mask | sampling_mask |
	    (descriptor.Type() != Prospero::ImageType::kColor3D ? array_pitch_mask : 0u);
	return descriptor.fields[4] == field4_expected &&
	       (descriptor.fields[5] & ~field5_ignored) == field5_expected;
}

bool IsSupportedDepthTextureEncoding(const ShaderTextureResource& descriptor, bool r128) {
	if (!IsCanonicalTextureEncoding(descriptor, r128)) {
		return false;
	}
	if (r128) {
		return true;
	}
	// Bits 0-7 name the mip-stats counter. A clear COMPRESSION_EN disables the metadata and its
	// settings. MaxUncompBlkSize/MaxCompBlkSize (bits 15-18) size DCC blocks; HTILE depth ignores them.
	constexpr uint32_t dcc_block_size_mask = 0x00078000u;
	const auto         metadata_control    = descriptor.fields[6] & 0x00ffff00u & ~dcc_block_size_mask;
	constexpr uint32_t pipe_aligned     = 1u << 19u;
	if (!descriptor.MetaCompress()) {
		return true;
	}
	if (descriptor.MsaaDepth() && !IsMultisampledTexture(descriptor.Type())) {
		return false;
	}
	constexpr uint32_t htile_control = pipe_aligned | 1u << 21u;
	const uint32_t expected_control  = htile_control | (descriptor.MsaaDepth() ? (1u << 10u) : 0u);
	const auto     metadata_addr     = descriptor.MetaAddr() << 8u;
	return metadata_control == expected_control && GuestRange {metadata_addr, 1}.Valid() &&
	       (metadata_addr & 0x7fffu) == 0 &&
	       descriptor.TileMode() == Prospero::TileMode::kDepth;
}

// A T# no texture can have, such as a stale one a shader reads and does not use, binds nothing and
// reads zero. Without null descriptors a null binding cannot be written (MoltenVK).
static void NoteImpossibleTexture(const RenderContext& context, std::atomic<uint32_t>& binds,
                                  const char* reason, const ShaderTextureResource& descriptor) {
	const auto count  = binds.fetch_add(1, std::memory_order_relaxed) + 1;
	const auto report = [&] {
		return fmt::format("texture {}: base={} last={} max={} extent={}x{}x{} type={} format={} "
		                   "tile={} dwords={:08x}",
		                   reason, descriptor.BaseLevel(), descriptor.LastLevel(), descriptor.MaxMip(),
		                   descriptor.Width5() + 1u, descriptor.Height5() + 1u,
		                   descriptor.Depth() + 1u, static_cast<uint32_t>(descriptor.Type()),
		                   static_cast<uint32_t>(descriptor.Format()),
		                   static_cast<uint32_t>(descriptor.TileMode()),
		                   fmt::join(descriptor.fields, ","));
	};
	if (!context.GetGraphics().null_descriptor_enabled) {
		EXIT("%s\n", report().c_str());
	}
	if (std::has_single_bit(count)) {
		Log::WriteToConsoleAndLog(
		    fmt::format("Warning: binding nothing for a {} ({} binds so far).\n", report(), count));
	}
}

// False when the T# encodes no depth texture and nothing is bound.
[[nodiscard]] static bool
ValidateSampledDepthBinding(const RenderContext&                       context,
                            const ShaderRecompiler::IR::ImageResource& resource,
                            const ShaderTextureResource& descriptor, const Image& image,
                            vk::Format view_format, uint64_t size) {
	const bool resource_ok = IsSupportedSampledDepthResource(resource);
	// Comparison sampling changes the host format, not the guest metadata encoding.
	const bool encoding_ok = descriptor.TileMode() != Prospero::TileMode::kDepth ||
	                         IsSupportedDepthTextureEncoding(descriptor, resource.r128);
	const bool view_ok =
	    IsSupportedSampledDepthView(image.info.pixel_format, view_format, descriptor.DstSelXYZW());
	if (resource_ok && encoding_ok && view_ok) {
		return true;
	}
	if (!encoding_ok) {
		static std::atomic<uint32_t> binds {0};
		NoteImpossibleTexture(context, binds, "whose words encode no depth texture", descriptor);
		return false;
	}
	const auto descriptor_pitch =
	    TileGetTexturePitch(descriptor.Format(), static_cast<uint32_t>(descriptor.Width5()) + 1u,
	                        descriptor.TileMode());
	EXIT("unsupported sampled depth image: resource=%d encoding=%d view=%d "
	     "class=%u numeric=%u dimension=%u mip_mode=%u read=%d written=%d atomic=%d compare=%d "
	     "guest_format=%u swizzle=0x%03x image_format=%d view_format=%d image_layers=%u "
	     "descriptor_type=%u base_array=%u depth=%u descriptor_pitch=%u target_pitch=%u "
	     "addr=0x%016" PRIx64 " size=0x%016" PRIx64
	     " dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
	     resource_ok, encoding_ok, view_ok,
	     static_cast<uint32_t>(resource.resource_class),
	     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(resource.dimension),
	     static_cast<uint32_t>(resource.mip_mode), resource.read, resource.written, resource.atomic,
	     resource.depth_compare, static_cast<uint32_t>(descriptor.Format()),
	     descriptor.DstSelXYZW(), static_cast<int>(image.info.pixel_format),
	     static_cast<int>(view_format), image.info.resources.layers,
	     static_cast<uint32_t>(descriptor.Type()), descriptor.BaseArray5(), descriptor.Depth(),
	     descriptor_pitch, image.info.pitch, descriptor.Base40(), size, descriptor.fields[0],
	     descriptor.fields[1], descriptor.fields[2], descriptor.fields[3], descriptor.fields[4],
	     descriptor.fields[5], descriptor.fields[6], descriptor.fields[7]);
}

// One predicate for the batch exclusion and the binding: a plain sampled read of the exact Z plane (R32/D32) of the
// D32 or D32S8 attachment, same extent, pitch and depth tiling, single mip and layer through a 2D view.
static bool IsSampledDepthAttachmentPlane(const ShaderRecompiler::IR::ImageResource& resource,
                                          const ShaderTextureResource& descriptor,
                                          const TextureCache::ImageDesc& sampled, const ImageInfo& target) {
	const auto& info = sampled.info;
	const auto& view = sampled.view_info;
	return !target.data.Empty() && info.data == target.data && resource.read && !resource.written &&
	       !resource.r128 && !resource.atomic && !resource.atomic64 && !resource.heap &&
	       resource.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled &&
	       !descriptor.MetaCompress() && info.guest_format == Prospero::BufferFormat::k32Float &&
	       target.guest_format == Prospero::BufferFormat::k32Float &&
	       (info.pixel_format == vk::Format::eR32Sfloat || info.pixel_format == vk::Format::eD32Sfloat) &&
	       (target.pixel_format == vk::Format::eD32Sfloat || target.pixel_format == vk::Format::eD32SfloatS8Uint) &&
	       info.tile_mode == Prospero::TileMode::kDepth && target.tile_mode == Prospero::TileMode::kDepth &&
	       info.extent == target.extent && info.pitch == target.pitch && info.samples == 1 && target.samples == 1 &&
	       info.resources.levels == 1 && info.resources.layers == 1 && target.resources.levels == 1 &&
	       target.resources.layers == 1 && !info.HasStencil() && !info.HasMetadata() &&
	       view.type == vk::ImageViewType::e2D && view.base_level == 0 && view.level_count == 1 &&
	       view.base_layer == 0 && view.layer_count == 1;
}

static bool IsSupportedStorageTextureDescriptor(const ShaderRecompiler::IR::ImageResource& resource,
                                                const ShaderTextureResource& descriptor) {
	const auto tile              = descriptor.TileMode();
	const bool is_color_1d       = descriptor.Type() == Prospero::ImageType::kColor1D;
	const bool is_color_1d_array = descriptor.Type() == Prospero::ImageType::kColor1DArray;
	const bool valid_1d_slice =
	    (is_color_1d && descriptor.Depth() == 0) ||
	    (is_color_1d_array && descriptor.BaseArray5() <= descriptor.Depth());
	const bool is_1d = resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim1D &&
	                   descriptor.Height5() == 0 && valid_1d_slice;
	const bool is_1d_array =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim1DArray &&
	    is_color_1d_array && descriptor.Height5() == 0 &&
	    descriptor.BaseArray5() <= descriptor.Depth();
	const bool is_color_2d       = descriptor.Type() == Prospero::ImageType::kColor2D;
	const bool is_color_2d_array = descriptor.Type() == Prospero::ImageType::kColor2DArray;
	const bool valid_2d_slice =
	    (is_color_2d && descriptor.Depth() == 0) ||
	    (is_color_2d_array && descriptor.BaseArray5() <= descriptor.Depth());
	const bool is_2d =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2D && valid_2d_slice;
	// Storage cube coordinates address individual faces, including partial cube views.
	const bool is_cube = resource.cube && descriptor.Type() == Prospero::ImageType::kCube &&
	                     descriptor.Width5() == descriptor.Height5() &&
	                     descriptor.BaseArray5() <= descriptor.Depth();
	const bool is_2d_array =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2DArray &&
	    ((!resource.cube && is_color_2d_array && descriptor.BaseArray5() <= descriptor.Depth()) ||
	     is_cube);
	const bool is_3d = resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim3D &&
	                   descriptor.Type() == Prospero::ImageType::kColor3D &&
	                   descriptor.BaseArray5() == 0;
	const bool is_2d_msaa =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaa &&
	    descriptor.Type() == Prospero::ImageType::kColor2DMsaa && descriptor.Depth() == 0 &&
	    descriptor.BaseArray5() == 0;
	TileTextureBlockLayout tile_layout {};
	bool                   supported_tile = false;
	switch (tile) {
		case Prospero::TileMode::kLinear: supported_tile = true; break;
		case Prospero::TileMode::kDepth:
			supported_tile =
			    !resource.read && !Prospero::IsFmaskTextureFormat(descriptor.Format()) &&
			    (is_2d || is_2d_array) &&
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		case Prospero::TileMode::kStandard256B:
			supported_tile =
			    (is_2d || is_2d_array) &&
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		case Prospero::TileMode::kStandard4KB:
		case Prospero::TileMode::kStandard64KB:
			supported_tile =
			    TileGetTextureBlockLayout(descriptor.Format(), tile, is_3d, tile_layout);
			break;
		case Prospero::TileMode::kRenderTarget:
			supported_tile =
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		default: break;
	}
	const auto swizzle = descriptor.DstSelXYZW();
	const bool supported_swizzle =
	    IsValidImageSwizzle(swizzle) &&
	    (swizzle == DstSel(4, 5, 6, 7) || !resource.read || resource.atomic);
	// A 4.8 fixed-point MIN_LOD at or below BASE_LEVEL clamps no level of the view.
	return (is_1d || is_1d_array || is_2d || is_2d_array || is_3d || is_2d_msaa) &&
	       supported_tile && descriptor.BaseLevel() <= descriptor.LastLevel() &&
	       descriptor.MinLod() <= descriptor.BaseLevel() * 256u && supported_swizzle &&
	       descriptor.BCSwizzle() == 0 && !descriptor.MsaaDepth();
}

void ValidateStorageTexture(const ShaderRecompiler::IR::ImageResource& resource,
                            const ShaderTextureResource& descriptor, uint64_t size) {
	const auto format        = descriptor.Format();
	const bool resource_ok   = IsSupportedStorageImageResource(resource);
	const bool descriptor_ok = IsSupportedStorageTextureDescriptor(resource, descriptor);
	const bool encoding_ok   = IsCanonicalTextureEncoding(descriptor, resource.r128);
	const bool uint_resource    = resource.numeric_class == Prospero::TextureNumericClass::Uint;
	const bool raw_sint_storage = uint_resource &&
	    ShaderRecompiler::IR::RawSignedStorageFormat(resource, format) != Prospero::BufferFormat::kInvalid;
	const auto numeric_class =
	    Prospero::SampledTextureNumericClass(Prospero::RemapTextureFormat(format));
	const bool format_ok = resource.atomic
	    ? ShaderRecompiler::IR::IsSupportedAtomicImageFormat(format, resource.atomic64)
	    : raw_sint_storage || (numeric_class != Prospero::TextureNumericClass::Unsupported &&
	                           numeric_class != Prospero::TextureNumericClass::Sint &&
	                           uint_resource == (numeric_class == Prospero::TextureNumericClass::Uint));
	if (resource_ok && descriptor_ok && encoding_ok && format_ok && size != 0) {
		return;
	}
	EXIT("unsupported storage texture: resource=%d descriptor=%d encoding=%d format=%d "
	     "class=%u numeric=%u dimension=%u mip_mode=%u atomic=%d compare=%d "
	     "base_level=%u last_level=%u max_mip=%u min_lod=%u base_array=%u bc=%u msaa=%d "
	     "depth_tile_bpe=%u swizzle_ok=%d "
	     "addr=0x%016" PRIx64 " size=0x%016" PRIx64
	     " extent=%ux%ux%u type=%u format=%u tile=%u swizzle=0x%03x read=%d written=%d "
	     "dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
	     resource_ok, descriptor_ok, encoding_ok, format_ok,
	     static_cast<uint32_t>(resource.resource_class),
	     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(resource.dimension),
	     static_cast<uint32_t>(resource.mip_mode), resource.atomic, resource.depth_compare,
	     descriptor.BaseLevel(), descriptor.LastLevel(), descriptor.MaxMip(), descriptor.MinLod(),
	     descriptor.BaseArray5(), descriptor.BCSwizzle(), descriptor.MsaaDepth(),
	     Prospero::RenderTargetBytesPerElement(format),
	     IsValidImageSwizzle(descriptor.DstSelXYZW()), descriptor.Base40(), size,
	     static_cast<uint32_t>(descriptor.Width5()) + 1u,
	     static_cast<uint32_t>(descriptor.Height5()) + 1u,
	     static_cast<uint32_t>(descriptor.Depth()) + 1u, static_cast<uint32_t>(descriptor.Type()),
	     static_cast<uint32_t>(format), static_cast<uint32_t>(descriptor.TileMode()),
	     descriptor.DstSelXYZW(), resource.read, resource.written, descriptor.fields[0],
	     descriptor.fields[1], descriptor.fields[2], descriptor.fields[3], descriptor.fields[4],
	     descriptor.fields[5], descriptor.fields[6], descriptor.fields[7]);
}

// sRGB views decode before filtering; a sampler that skips degamma reads through a UNorm view.
static vk::Format SampledViewFormat(const GraphicContext& graphics, Prospero::BufferFormat format,
                                    vk::Format pixel_format, bool skip_degamma) {
	if (skip_degamma) return SrgbUnormViewFormat(pixel_format);
	switch (format) {
		case Prospero::BufferFormat::k8Srgb:
			return graphics.r8_srgb_views ? vk::Format::eR8Srgb : pixel_format;
		case Prospero::BufferFormat::k8_8Srgb:
			return graphics.r8g8_srgb_views ? vk::Format::eR8G8Srgb : pixel_format;
		default: return pixel_format;
	}
}

static ImageViewInfo TextureViewInfo(const ShaderRecompiler::IR::ImageResource& resource,
                                     const ShaderTextureResource& descriptor, vk::Format format,
                                     const SurfaceFormatInfo& surface_format, bool storage,
                                     uint32_t view_levels, uint32_t image_layers) {
	ImageViewInfo view {};
	view.format      = format;
	view.aspect      = vk::ImageAspectFlagBits::eColor;
	view.base_level  = descriptor.BaseLevel();
	view.level_count = view_levels;
	// Past the last level, the minimum LOD selects the last level.
	const auto base_lod = view.base_level * 256u;
	const auto min_lod  = std::min(uint32_t {descriptor.MinLod()}, descriptor.LastLevel() * 256u);
	if (min_lod > base_lod) {
		view.min_lod = min_lod - base_lod;
	}
	if (resource.sample_min_lod != 0u) {
		// The shader clamps the LOD, so the view must not need VK_EXT_image_view_min_lod.
		EXIT_IF(storage || resource.sample_min_lod != view.min_lod);
		view.min_lod = 0;
	}
	if (resource.view_min_level != 0u) {
		// Unmipmapped samplers read the level the minimum LOD selects: start the view there.
		EXIT_IF(storage || resource.view_min_level >= view.level_count ||
		        resource.view_min_level != view.min_lod / 256u);
		view.base_level += resource.view_min_level;
		view.level_count -= resource.view_min_level;
		view.min_lod = 0;
	}
	// A view cut at MAX_MIP ends before LAST_LEVEL.
	view.min_lod = std::min(view.min_lod, (view.level_count - 1u) * 256u);
	view.usage = storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlagBits::eSampled;
	view.mapping =
	    storage || resource.conversion_format != Prospero::BufferFormat::kInvalid
	        ? vk::ComponentMapping {}
	        : TextureGetComponentMapping(descriptor.DstSelXYZW(), surface_format.host_to_storage);
	const auto base_layer = descriptor.Type() == Prospero::ImageType::kColor1D ||
	                                descriptor.Type() == Prospero::ImageType::kColor2D ||
	                                descriptor.Type() == Prospero::ImageType::kColor2DMsaa
	                            ? 0u
	                            : descriptor.BaseArray5();
	switch (resource.dimension) {
		case ShaderRecompiler::Decoder::ImageDimension::Dim3D:
			view.type        = vk::ImageViewType::e3D;
			view.base_layer  = 0;
			view.layer_count = 1;
			break;
		case ShaderRecompiler::Decoder::ImageDimension::Dim1DArray:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DArray:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaaArray:
			view.type       = vk::ImageViewType::e2DArray;
			view.base_layer = base_layer;
			if (view.base_layer >= image_layers) {
				EXIT("texture array base layer is out of bounds\n");
			}
			view.layer_count = image_layers - view.base_layer;
			break;
		case ShaderRecompiler::Decoder::ImageDimension::Dim1D:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2D:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaa:
			view.type       = vk::ImageViewType::e2D;
			view.base_layer = base_layer;
			if (view.base_layer >= image_layers) {
				EXIT("texture base layer is out of bounds\n");
			}
			view.layer_count = 1;
			break;
		default: EXIT("unsupported texture view dimension\n");
	}
	return view;
}

static bool ResolveTextureMipViewIn(ImageInfo& info, uint32_t physical_levels, bool metadata,
                                    uint32_t view_levels, uint32_t& base_level,
                                    bool rebase_past_max) {
	if (!info.IsTiled()) {
		return false;
	}
	ImageInfo physical = info;
	// A view entirely past MAX_MIP addresses its own chain starting at its base mip (PPSA02110
	// compresses mip 1 through a T# that declares one level).
	if (rebase_past_max && base_level >= physical_levels) {
		const auto mip  = info.MipExtent(base_level);
		physical.extent = {mip.width, mip.height, info.IsVolume() ? mip.depth : 1u};
		physical_levels = view_levels;
	}
	physical.resources.levels = physical_levels;
	physical.UpdateSize();
	info.UpdateSize();
	const auto same_mip = [&](uint32_t target, uint32_t source) {
		return physical.mip_layout[target] == info.mip_layout[source] &&
		       physical.MipExtent(target) == info.MipExtent(source);
	};
	if (physical.first_tail_level == info.first_tail_level &&
	    physical.tiled_slice_stride == info.tiled_slice_stride &&
	    physical.data.size == info.data.size) {
		bool matches = true;
		for (uint32_t level = 0; level < physical_levels; ++level) {
			matches &= same_mip(level, level);
		}
		if (matches) {
			return true;
		}
	}
	if (metadata ||
	    (info.TransferLayers() > 1 && physical.tiled_slice_stride != info.tiled_slice_stride)) {
		return false;
	}
	// T# addresses the last mip. A view can select the same stored subresources
	// with different mip indices; inaccessible mips need no host representation.
	for (uint32_t base = 0; base + view_levels <= physical_levels; ++base) {
		bool matches = true;
		for (uint32_t i = 0; i < view_levels; ++i) {
			const auto source = base_level + i;
			const auto target = base + i;
			if (!same_mip(target, source) ||
			    (target >= physical.first_tail_level) != (source >= info.first_tail_level)) {
				matches = false;
				break;
			}
		}
		if (matches) {
			info       = std::move(physical);
			base_level = base;
			return true;
		}
	}
	return false;
}

// Fork: a view past MAX_MIP first keeps the pre-rebase resolution (a mip-tail view, e.g. base 6 of
// a 6-level 1920x1080 chain, matches a stored mip of the declared chain); only a view that matches
// nothing there is rebased onto its own chain.
static bool ResolveTextureMipView(ImageInfo& info, uint32_t physical_levels, bool metadata,
                                  uint32_t view_levels, uint32_t& base_level) {
	if (base_level >= physical_levels) {
		ImageInfo kept      = info;
		uint32_t  kept_base = base_level;
		if (ResolveTextureMipViewIn(kept, physical_levels, metadata, view_levels, kept_base,
		                            false)) {
			info       = std::move(kept);
			base_level = kept_base;
			return true;
		}
	}
	return ResolveTextureMipViewIn(info, physical_levels, metadata, view_levels, base_level, true);
}

namespace {

// What ResolveTexture derives from a T# and the shader's image resource alone, before the
// texture cache lookup: the image and view descriptions and the formats the checks after the
// lookup compare.
struct ResolvedTextureDesc {
	TextureCache::ImageDesc desc;
	vk::Format              pixel_format      = vk::Format::eUndefined;
	vk::Format              view_format       = vk::Format::eUndefined;
};

// KYTY_TEXTURE_DESC_MEMO (default 1; 0 = off; 2 = verify): ResolveTexture keeps the
// description it derived for a (resource, T#) pair and reuses it the next time any draw binds
// the same T# through an equal resource, skipping the descriptor decode, the tiled mip layout
// (ImageInfo::UpdateSize) and the view setup. The description is a pure function of those
// inputs; the texture cache lookup and every check against the image found still run per
// bind. Image heap resources (which also depend on the guest mapping) are not kept. 2 = derive
// anyway and exit on any difference with the kept description.
uint32_t TextureDescMemoMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<uint32_t>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_TEXTURE_DESC_MEMO");
		return value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
	}));
	return mode;
}

struct TextureDescMemoEntry {
	bool                                valid = false;
	ShaderRecompiler::IR::DescriptorValue value;
	ShaderRecompiler::IR::ImageResource resource;
	ResolvedTextureDesc                 resolved;
	// The image FindImage gave for resolved.desc (KYTY_FIND_IMAGE_MEMO); reset with the entry.
	TextureCache::FindImageMemo find;
	// KYTY_RESOLVE_INPLACE: the program-owned resource equal to `resource` (PrepareBindings only); a
	// published program's info never changes or moves, so its address stands for its content.
	const ShaderRecompiler::IR::ImageResource* stable = nullptr;
};

// Direct-mapped, one per host thread that resolves textures (the GPU thread, and the
// KYTY_CP_PIPELINE back thread): no lock, no shared state.
// 32768 slots (~32 MB per thread, allocated on first use): at 4096 nearly every miss was a key evicted by a
// slot conflict; 32768 cuts those conflicts by ~85 % on the measured scenes.
constexpr size_t TextureDescMemoSlots = 32768;
thread_local std::unique_ptr<std::array<TextureDescMemoEntry, TextureDescMemoSlots>>
    t_texture_desc_memo;
// Bumped when a RenderExecutor (so a render context) is created or destroyed: the programs and images
// an entry names may be gone, and the next context may reuse their addresses and image ids.
std::atomic<uint64_t> g_texture_desc_memo_generation {0};
thread_local uint64_t t_texture_desc_memo_generation = 0;

// The calling thread's memo (null when it has none and !create), emptied if a context came or went.
std::array<TextureDescMemoEntry, TextureDescMemoSlots>* TextureDescMemo(bool create) {
	const auto generation = g_texture_desc_memo_generation.load(std::memory_order_relaxed);
	if (t_texture_desc_memo_generation != generation) {
		t_texture_desc_memo.reset();
		t_texture_desc_memo_generation = generation;
	}
	if (create && !t_texture_desc_memo) {
		t_texture_desc_memo = std::make_unique<std::array<TextureDescMemoEntry, TextureDescMemoSlots>>();
	}
	return t_texture_desc_memo.get();
}

size_t TextureDescMemoSlot(const ShaderRecompiler::IR::ImageResource& resource,
                           const ShaderRecompiler::IR::DescriptorValue& value) noexcept {
	uint64_t hash = 0x9e3779b97f4a7c15ull ^ value.dword_count;
	for (const auto dword: value.dwords) {
		hash = (hash ^ dword) * 0x100000001b3ull;
		hash ^= hash >> 29u;
	}
	hash = (hash ^ reinterpret_cast<uintptr_t>(&resource)) * 0x9e3779b97f4a7c15ull;
	return static_cast<size_t>(hash >> 40u) & (TextureDescMemoSlots - 1u);
}

bool SameResolvedTextureDesc(const ResolvedTextureDesc& a, const ResolvedTextureDesc& b) {
	const auto& x = a.desc.info;
	const auto& y = b.desc.info;
	return a.pixel_format == b.pixel_format && a.view_format == b.view_format &&
	       a.desc.type == b.desc.type &&
	       a.desc.heap == b.desc.heap && a.desc.view_info == b.desc.view_info &&
	       x.data == y.data && x.stencil == y.stencil && x.metadata.range == y.metadata.range &&
	       x.metadata.kind == y.metadata.kind && x.metadata.dcc_alpha_msb == y.metadata.dcc_alpha_msb &&
	       x.pixel_format == y.pixel_format && x.guest_format == y.guest_format &&
	       x.type == y.type && x.extent == y.extent && x.resources == y.resources &&
	       x.pitch == y.pitch && x.bytes_per_block == y.bytes_per_block &&
	       x.samples == y.samples && x.tile_mode == y.tile_mode &&
	       // UpdateSize no longer re-zeroes records past resources.levels (equal on both sides here).
	       std::equal(x.mip_layout.begin(),
	                  x.mip_layout.begin() + std::min<size_t>(x.resources.levels, x.mip_layout.size()),
	                  y.mip_layout.begin()) &&
	       x.tiled_slice_stride == y.tiled_slice_stride && x.first_tail_level == y.first_tail_level &&
	       std::memcmp(&x.tiling, &y.tiling, sizeof(x.tiling)) == 0;
}

bool SameResolvedTextureBacking(ResolvedTextureDesc a, const ResolvedTextureDesc& b) {
	// Views retain their own access/swizzle; alias admission compares only shared storage.
	a.desc.type = b.desc.type;
	a.desc.view_info = b.desc.view_info;
	return SameResolvedTextureDesc(a, b);
}

bool GuestComputeImageAliasesCompatible(const ResolvedTextureDesc& a, const ResolvedTextureDesc& b, LibKernel::Memory::DirectGpuResourceAccess a_access, LibKernel::Memory::DirectGpuResourceAccess b_access, bool draw) {
	using LibKernel::Memory::DirectGpuResourceAccess;
	if (SameResolvedTextureBacking(a, b)) return true;
	const auto single_pixel = [](const ResolvedTextureDesc& image, DirectGpuResourceAccess access) {
		const auto& info = image.desc.info;
		return access == DirectGpuResourceAccess::Read && image.desc.type == TextureCache::BindingType::Texture &&
		       info.type == Prospero::ImageType::kColor2D &&
		       (info.guest_format == Prospero::BufferFormat::k8_8_8_8UNorm ||
		        info.guest_format == Prospero::BufferFormat::k8_8_8_8Srgb) &&
		       info.tile_mode == Prospero::TileMode::kLinear && info.extent == vk::Extent3D {1, 1, 1} &&
		       info.resources.levels == 1 && info.resources.layers == 1 && info.samples == 1 &&
		       info.data.size == 256 && !info.HasMetadata() && !info.HasStencil();
	};
	// The widened cache leases can overlap even when the canonical texture bytes are disjoint.
	if (draw && single_pixel(a, a_access) && single_pixel(b, b_access)) {
		const auto& x = a.desc.info.data;
		const auto& y = b.desc.info.data;
		if (x.End() <= y.address || y.End() <= x.address) return true;
	}
	// Depth planes keep one guest slice per layer, which the old linear_size equality always held.
	const auto read_view = [](const ResolvedTextureDesc& d, DirectGpuResourceAccess access) {
		const auto& i = d.desc.info;
		return access == DirectGpuResourceAccess::Read && d.desc.type == TextureCache::BindingType::Texture &&
		       i.guest_format == Prospero::BufferFormat::k16UNorm && i.tile_mode == Prospero::TileMode::kDepth &&
		       i.samples == 1 && i.resources.levels == 1 && i.first_tail_level > 0 && !i.IsVolume() &&
		       (i.IsDepth() || i.LinearLayout().mips[0].size == i.tiled_slice_stride) && !i.HasMetadata() && !i.HasStencil() &&
		       i.pixel_format == d.pixel_format && d.view_format == d.pixel_format;
	};
	if (!read_view(a, a_access) || !read_view(b, b_access)) return false;
	const auto depth = vk::Format::eD16Unorm, color = vk::Format::eR16Unorm;
	if (!((a.pixel_format == depth && b.pixel_format == color) || (a.pixel_format == color && b.pixel_format == depth))) return false;
	// The depth-plane and ordinary texture paths encode the unused tail differently; main derives the staging stride.
	auto same_format = a;
	same_format.pixel_format = same_format.view_format = same_format.desc.info.pixel_format = b.pixel_format;
	same_format.desc.info.first_tail_level = b.desc.info.first_tail_level;
	return SameResolvedTextureBacking(same_format, b);
}

} // namespace

#if defined(KYTY_FEX_TEST_HOOKS)
bool GuestComputeImageBackingForTest() {
	ResolvedTextureDesc sampled {};
	sampled.pixel_format = sampled.view_format = vk::Format::eR16G16B16A16Sfloat;
	sampled.desc.type = TextureCache::BindingType::Texture;
	sampled.desc.info.data = {0x10000, 0x800000};
	sampled.desc.info.pixel_format = sampled.pixel_format;
	sampled.desc.info.guest_format = Prospero::BufferFormat::k16_16_16_16Float;
	sampled.desc.info.extent = vk::Extent3D {1024, 1024, 1};
	sampled.desc.info.bytes_per_block = 8;
	sampled.desc.view_info.usage = vk::ImageUsageFlagBits::eSampled;
	sampled.desc.view_info.mapping = {vk::ComponentSwizzle::eR, vk::ComponentSwizzle::eG, vk::ComponentSwizzle::eB, vk::ComponentSwizzle::eA};
	auto storage = sampled;
	storage.desc.type = TextureCache::BindingType::Storage;
	storage.desc.view_info.usage = vk::ImageUsageFlagBits::eStorage;
	storage.desc.view_info.mapping = vk::ComponentMapping {};
	if (SameResolvedTextureDesc(sampled, storage) || !SameResolvedTextureBacking(sampled, storage)) return false;
	const auto sampled_view = sampled.desc.view_info, storage_view = storage.desc.view_info;
	if (!SameResolvedTextureBacking(storage, sampled) || sampled.desc.view_info != sampled_view || storage.desc.view_info != storage_view) return false;
	storage.desc.info.data.size += 4;
	if (SameResolvedTextureBacking(sampled, storage)) return false;
	storage = sampled;
	storage.desc.info.mip_layout[0].pitch += 1;
	if (SameResolvedTextureBacking(sampled, storage)) return false;

	using Access = LibKernel::Memory::DirectGpuResourceAccess;
	auto tiny = sampled;
	tiny.pixel_format = tiny.view_format = tiny.desc.info.pixel_format = vk::Format::eR8G8B8A8Unorm;
	tiny.desc.info.guest_format = Prospero::BufferFormat::k8_8_8_8UNorm;
	tiny.desc.info.type = Prospero::ImageType::kColor2D;
	tiny.desc.info.tile_mode = Prospero::TileMode::kLinear;
	tiny.desc.info.bytes_per_block = 4;
	tiny.desc.info.extent = vk::Extent3D {1, 1, 1};
	tiny.desc.info.data = {0x571a7c400, 0};
	tiny.desc.info.UpdateSize();
	auto adjacent = tiny;
	adjacent.desc.info.data.address += 0x200;
	if (tiny.desc.info.data.size != 256 ||
	    !GuestComputeImageAliasesCompatible(tiny, adjacent, Access::Read, Access::Read, true) ||
	    !GuestComputeImageAliasesCompatible(adjacent, tiny, Access::Read, Access::Read, true) ||
	    GuestComputeImageAliasesCompatible(tiny, adjacent, Access::Read, Access::Read, false) ||
	    GuestComputeImageAliasesCompatible(tiny, adjacent, Access::Read, Access::ReadWrite, true)) return false;
	auto srgb = tiny;
	srgb.pixel_format = srgb.view_format = srgb.desc.info.pixel_format = vk::Format::eR8G8B8A8Srgb;
	srgb.desc.info.guest_format = Prospero::BufferFormat::k8_8_8_8Srgb;
	srgb.desc.info.data = {0x571a7c200, 0};
	srgb.desc.info.UpdateSize();
	if (srgb.desc.info.data.size != 256 ||
	    !GuestComputeImageAliasesCompatible(tiny, srgb, Access::Read, Access::Read, true) ||
	    !GuestComputeImageAliasesCompatible(srgb, tiny, Access::Read, Access::Read, true) ||
	    GuestComputeImageAliasesCompatible(tiny, srgb, Access::Read, Access::Read, false) ||
	    GuestComputeImageAliasesCompatible(tiny, srgb, Access::Read, Access::ReadWrite, true)) return false;
	adjacent.desc.info.data.address -= 0x180;
	if (GuestComputeImageAliasesCompatible(tiny, adjacent, Access::Read, Access::Read, true)) return false;
	srgb.desc.info.data.address = tiny.desc.info.data.address;
	if (GuestComputeImageAliasesCompatible(tiny, srgb, Access::Read, Access::Read, true)) return false;

	sampled.pixel_format = sampled.view_format = sampled.desc.info.pixel_format = vk::Format::eR16Unorm;
	sampled.desc.info.guest_format = Prospero::BufferFormat::k16UNorm;
	sampled.desc.info.bytes_per_block = 2;
	sampled.desc.info.type = Prospero::ImageType::kColor2D;
	sampled.desc.info.tile_mode = Prospero::TileMode::kDepth;
	sampled.desc.info.resources.layers = 3;
	sampled.desc.info.extent = vk::Extent3D {1536, 1536, 1};
	sampled.desc.info.data = {0x10000, 0};
	sampled.desc.info.UpdateSize();
	auto depth = sampled;
	depth.pixel_format = depth.view_format = depth.desc.info.pixel_format = vk::Format::eD16Unorm;
	depth.desc.info.data.size = 0;
	depth.desc.info.UpdateSize();
	if (sampled.desc.info.LinearLayout().slice_stride == depth.desc.info.LinearLayout().slice_stride ||
	    sampled.desc.info.first_tail_level == depth.desc.info.first_tail_level ||
	    !GuestComputeImageAliasesCompatible(sampled, depth, Access::Read, Access::Read, false) ||
	    !GuestComputeImageAliasesCompatible(depth, sampled, Access::Read, Access::Read, false) ||
	    GuestComputeImageAliasesCompatible(sampled, depth, Access::ReadWrite, Access::Read, false)) return false;
	depth.desc.info.mip_layout[0].pitch += 1;
	return !GuestComputeImageAliasesCompatible(sampled, depth, Access::Read, Access::Read, false);
}
#endif

// The part of ResolveTexture before the texture cache lookup: no texture cache, no guest memory
// except, for image heap resources, whether the image is mapped (false: bind nothing).
static bool ResolveTextureDesc(const RenderContext& context,
                               const ShaderRecompiler::IR::ImageResource& resource,
                               const ShaderTextureResource& descriptor, ResolvedTextureDesc& out);

// The shader reads a multisampled image as 2D: it samples a single-sample copy of sample 0.
static bool ReadsFirstSample(const ShaderRecompiler::IR::ImageResource& resource,
                             const TextureCache::ImageDesc&             desc) {
	return !resource.written && desc.info.samples > 1 &&
	       resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2D;
}

static void NoteDepthFirstSample() {
	static std::atomic<uint32_t> binds {0};
	if (const auto count = binds.fetch_add(1, std::memory_order_relaxed) + 1;
	    std::has_single_bit(count)) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "Note: sampling sample 0 of a multisampled depth or stencil image ({} binds so far).\n",
		    count));
	}
}

TextureBinding RenderExecutor::ResolveTexture(const ShaderRecompiler::IR::ImageResource&   resource,
                                              const ShaderRecompiler::IR::DescriptorValue& value) {
	if (resource.atomic64 && !m_context.GetGraphics().shader_image_int64_atomics_enabled) {
		EXIT("64-bit image atomics require shaderImageInt64Atomics\n");
	}
	auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(value);
	const bool storage = resource.written;
	if (storage) {
		ValidateStorageImageResource(resource);
	}

	auto& texture_cache = m_context.GetTextureCache();
	if (descriptor.IsNull() || ShaderRecompiler::IR::DropsAtomicUpdates(resource, descriptor.Format())) {
		return {.layout = vk::ImageLayout::eGeneral};
	}
	if (resource.heap && !storage && descriptor.MipStatsCntEn()) {
		MipStats::MarkHeap(descriptor.MipStatsCntId());
	}
	// Image heap resolves do not follow the draws that sample them and storage access is not
	// sampling: neither reports samples.
	if (!resource.heap && !storage) {
		NoteLodStats(descriptor);
	}

	const auto          memo_mode = resource.heap ? 0u : TextureDescMemoMode();
	TextureDescMemoEntry* memo     = nullptr;
	if (memo_mode != 0) {
		memo = &(*TextureDescMemo(true))[TextureDescMemoSlot(resource, value)];
		if (!(memo->valid && memo->value == value && memo->resource == resource)) {
			memo = nullptr;
		} else if (memo_mode == 2) {
			ResolvedTextureDesc check;
			if (!ResolveTextureDesc(m_context, resource, descriptor, check) ||
			    !SameResolvedTextureDesc(check, memo->resolved)) {
				EXIT("KYTY_TEXTURE_DESC_MEMO=2: kept texture description differs: "
				     "dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
				     descriptor.fields[0], descriptor.fields[1], descriptor.fields[2],
				     descriptor.fields[3], descriptor.fields[4], descriptor.fields[5],
				     descriptor.fields[6], descriptor.fields[7]);
			}
		}
	}
	ResolvedTextureDesc          resolved_storage;
	const ResolvedTextureDesc*   resolved  = &resolved_storage;
	TextureCache::FindImageMemo* find_memo = nullptr;
	if (memo != nullptr) {
		resolved  = &memo->resolved;
		find_memo = &memo->find;
	} else {
		if (!ResolveTextureDesc(m_context, resource, descriptor, resolved_storage)) {
			return {.layout = vk::ImageLayout::eGeneral};
		}
		if (memo_mode != 0) {
			auto& entry    = (*t_texture_desc_memo)[TextureDescMemoSlot(resource, value)];
			entry.valid    = true;
			entry.value    = value;
			entry.resource = resource;
			entry.resolved = resolved_storage;
			entry.find     = {};
			entry.stable   = nullptr;
			find_memo      = &entry.find;
		}
	}
	const auto pixel_format = resolved->pixel_format;
	const auto view_format  = resolved->view_format;
	auto       desc         = resolved->desc;
 // PrepareGuestResourceBatch left this plane to the target lease under the same predicate: bind the attachment image itself, never a second image of its plane.
 if(!storage && m_guest_clears && m_guest_draw_resources && m_guest_depth_sampled_read==LibKernel::Memory::DirectCpuStatus::Ready &&
    desc.info.data==m_guest_depth_sampled_info.data) {
  const auto& target=m_guest_depth_sampled_info;
  auto& image=texture_cache.GetImage(m_guest_depth_sampled_image);
  if(!IsSampledDepthAttachmentPlane(resource,descriptor,desc,target) || !image.registered || !image.info.IsDepth() || image.depth_id ||
     image.info.data!=target.data || image.info.extent!=target.extent || image.info.pitch!=target.pitch || image.info.pixel_format!=target.pixel_format ||
     image.info.tile_mode!=target.tile_mode || image.info.samples!=target.samples) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=depth_sampled_view");
  if(!ValidateSampledDepthBinding(m_context,resource,descriptor,image,pixel_format,desc.info.data.size)) return {.layout=vk::ImageLayout::eGeneral};
  return TextureBinding {m_guest_depth_sampled_image,nullptr,std::move(desc)};
 }
 if(const auto owner=m_context.GuestComputeOwner()) {
  const auto canonical=owner->CanonicalAddress(desc.info.data.address,desc.info.data.size);
  if(canonical) desc.info.data.address=canonical;
  else if((!storage && !resource.read) || (!resource.r128 && descriptor.MetaCompress()) || !m_context.BorrowedGuestImage(desc.info.data,storage))
   throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_not_admitted");
 }
 std::optional<vk::ClearColorValue> dcc_constant;
 if(const auto owner=m_context.GuestComputeOwner();owner && desc.info.HasMetadata()) {
  // PrepareGuestResourceBatch leased this range for reading (and writing for a storage image); keys other than 0xff would need the native clear/decompression path.
  const auto range=desc.info.metadata.range;std::vector<uint8_t> keys(TextureCache::GuestDccReadRefusal(desc.info,storage) ? 0 : range.size);
  const auto status=keys.empty() || !owner->ContainsBacking(range.address,range.size) ? LibKernel::Memory::DirectCpuStatus::AccessDenied : owner->CopyBacking(range.address,keys);
  // Keys uniformly 0x20 (register clear): the texture pipe cannot decode them and the native path never applies a noted CB word to a texture, so it binds the raw data; do the same,
  // unless a host-only constant clear of this range left the raw data stale (the native path would keep that clear).
  // Not for a storage write: publishing would replace the clear held in the CB register by the stale raw data.
  const bool register_clear=!storage && status==LibKernel::Memory::DirectCpuStatus::Ready && TextureCache::GuestDccRegisterClear(keys) && !TextureCache::GuestDccHostCleared(range.address);
  if(static std::atomic<uint32_t> printed{0};register_clear && printed.load(std::memory_order_relaxed)<8 && printed.fetch_add(1)<8) std::fprintf(stderr,"GUEST_DCC_REGISTER_CLEAR_RAW address=%llx data=%llx+%llx\n",(unsigned long long)range.address,(unsigned long long)desc.info.data.address,(unsigned long long)desc.info.data.size);
  // Uniform constant keys (0x00/0x40/0x80/0xc0): like the native path, the image is cleared to the decoded color, on the host only (read lease).
  if(vk::ClearColorValue clear{};!register_clear && status==LibKernel::Memory::DirectCpuStatus::Ready && TextureCache::GuestDccConstantClear(desc,keys,clear)) { dcc_constant=clear;TextureCache::NoteGuestDccHostClear(range.address); }
  if(!register_clear && !dcc_constant && (status!=LibKernel::Memory::DirectCpuStatus::Ready || !TextureCache::GuestDccUncompressed(keys))) {
   const bool uniform=!keys.empty() && std::all_of(keys.begin(),keys.end(),[&](auto key){return key==keys.front();});
   // Diagnostic: the image data the batch leased (elements equal to the first, first 16 bytes) and the last CB clear word noted for this DCC range.
   std::vector<uint8_t> data(status==LibKernel::Memory::DirectCpuStatus::Ready ? desc.info.data.size : 0);
   const bool data_read=!data.empty() && owner->CopyBacking(desc.info.data.address,data)==LibKernel::Memory::DirectCpuStatus::Ready;
   const size_t element=std::max<size_t>(desc.info.bytes_per_block,1);
   // Counts, not a flag: the range includes tile padding an image writer may leave untouched.
   uint64_t elements=0,equal=0,mismatch=UINT64_MAX;
   if(data_read) for(size_t at=0;at+element<=data.size();at+=element,++elements) { if(std::memcmp(data.data(),data.data()+at,element)==0) ++equal; else if(mismatch==UINT64_MAX) mismatch=at; }
   std::array<uint64_t,2> head{};if(data_read) std::memcpy(head.data(),data.data(),std::min<size_t>(sizeof(head),data.size()));
   uint64_t clear_word=0;const bool clear_noted=TextureCache::LastGuestDccClear(range.address,clear_word);
   char what[512];std::snprintf(what,sizeof(what),"GUEST_COMPUTE_REFUSED phase=%s status=%u address=%llx size=%llx first=%02x uniform=%u guest_format=%u view_format=%u data=%llx+%llx extent=%ux%ux%u data_read=%u data_equal=%llu/%llu first_mismatch=%llx data_head=%016llx,%016llx clear_noted=%u clear_word=%016llx",storage ? "image_dcc_write_keys" : "image_dcc_keys",unsigned(status),(unsigned long long)range.address,(unsigned long long)range.size,keys.empty() || status!=LibKernel::Memory::DirectCpuStatus::Ready ? 0u : unsigned(keys.front()),unsigned(uniform && status==LibKernel::Memory::DirectCpuStatus::Ready),unsigned(desc.info.guest_format),unsigned(resolved->view_format),(unsigned long long)desc.info.data.address,(unsigned long long)desc.info.data.size,desc.info.extent.width,desc.info.extent.height,desc.info.extent.depth,unsigned(data_read),(unsigned long long)equal,(unsigned long long)elements,(unsigned long long)mismatch,(unsigned long long)head[0],(unsigned long long)head[1],unsigned(clear_noted),(unsigned long long)clear_word);
   std::fprintf(stderr,"%s\n",what);
   throw std::runtime_error(what);
  }
  desc.info.metadata={};find_memo=nullptr;
 }

	desc.guest_sampled_snapshot=Common::GuestMemory::base && !storage &&
	                            !resolved->desc.info.HasMetadata() && !descriptor.MetaCompress();
	auto id = [&] {
		PerfStats::ScopedTimer find_timer(PerfStats::Counter::BindFindImageNs, PerfStats::SrtProfEnabled());
		return texture_cache.FindImage(desc, false, find_memo, !resolved->desc.info.HasMetadata() && !descriptor.MetaCompress());
	}();
	if (!id) {
		// Another extent at the address holds it; the heap retries once an image is created.
		return {.desc = std::move(desc), .layout = vk::ImageLayout::eGeneral};
	}
	if (dcc_constant) {
		texture_cache.ClearGuestDccConstant(id, desc, *dcc_constant);
	}
	auto*      image               = &texture_cache.GetImage(id);
	const bool stencil_association = static_cast<bool>(image->depth_id);
	if (resource.depth_compare) {
		NoteDepthCompareBind(desc.info.guest_format, image->info.pixel_format,
		                     !stencil_association && !image->info.IsDepth());
	}
	if (stencil_association) {
		id    = image->depth_id;
		image = &texture_cache.GetImage(id);
	} else if (image->info.IsDepth()) {
		if (storage) {
			EXIT("depth target cannot be bound as a storage image\n");
		}
		if (!ValidateSampledDepthBinding(m_context, resource, descriptor, *image, pixel_format,
		                                 desc.info.data.size)) {
			return {.layout = vk::ImageLayout::eGeneral};
		}
	} else if (storage) {
		ValidateStorageColorView(image->info.pixel_format, view_format, descriptor.DstSelXYZW());
	} else {
		// Set after FindImage, whose metadata clears need the attachment-capable format.
		desc.view_info.format = SampledViewFormat(m_context.GetGraphics(), desc.info.guest_format,
		                                          pixel_format, resource.skip_degamma);
		(void)SelectSampledColorView(image->info.pixel_format, desc.view_info.format,
		                             descriptor.DstSelXYZW());
	}
	const bool first_sample = ReadsFirstSample(resource, desc);
	if (first_sample && image->info.IsDepth()) {
		NoteDepthFirstSample();
	}
	TextureBinding binding {id, nullptr, std::move(desc)};
	binding.first_sample = first_sample;
	return binding;
}

namespace {

// KYTY_RESOLVE_INPLACE (default 1 = on; 0 = off, every bind through ResolveTexture as before; 2 =
// verify), with KYTY_TEXTURE_DESC_MEMO=1 only: when PrepareBindings binds a program texture whose kept
// description is in the memo, it writes the binding straight into its slot (one copy of the
// description instead of three, no scratch description) and knows the resource by its address
// instead of comparing it field by field. An address holds for one render context: the memos are
// dropped when a RenderExecutor is created or destroyed. Any other case runs ResolveTexture. 2 = also
// resolve each such binding through ResolveTexture and compare ("PERF resolveinplace"). Switchable
// between frames: KYTY_AB_FLAG=resolve_inplace.
uint32_t ResolveInplaceMode() noexcept {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_RESOLVE_INPLACE");
		const auto  m     = value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
		if (value != nullptr) {
			std::printf("KYTY_RESOLVE_INPLACE=%u\n", m);
		}
		return m;
	}();
	return mode;
}

// KYTY_TEXTURE_SLOT_MEMO (default 1 = on; 0 = off; 2 = verify), with KYTY_RESOLVE_INPLACE and
// KYTY_FIND_IMAGE_MEMO=1: a texture slot whose program texture and T# are those of the previous draw in
// that slot keeps the description it already holds and its view, while no image was (un)registered.
// It skips the hash and table read of the description memo, the copy of the description, the
// checks of its format and the view search. Everything a bind does to the image is still done:
// access tick, LRU touch, bind flags, refresh, transitions. Not kept: written, multisampled read as 2D,
// stencil and color-metadata textures, parts of a depth image. The slots live in the executor, so in one
// render context. 2 = also resolve each kept slot through ResolveTexture and compare ("PERF resolveinplace"). Switchable between
// frames: KYTY_AB_FLAG=texture_slot_memo.
uint32_t TextureSlotMemoMode() noexcept {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_TEXTURE_SLOT_MEMO");
		const auto  m     = value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
		if (value != nullptr) {
			std::printf("KYTY_TEXTURE_SLOT_MEMO=%u\n", m);
		}
		return m;
	}();
	return mode;
}

// KYTY_TEXTURE_PREPASS (default 1, 0 = off), with KYTY_RESOLVE_INPLACE and KYTY_FIND_IMAGE_MEMO=1: before it resolves a
// stage's textures one by one, PrepareBindings asks the processor for all their memo entries at once (they are
// spread over ~32 MB, one cache miss after the other otherwise), then replays the kept images under one
// texture cache lock instead of one per texture. Check: KYTY_RESOLVE_INPLACE=2 resolves each texture again and
// compares. "PERF resolveinplace" batched= counts the textures served. KYTY_AB_FLAG=texture_prepass.
bool TexturePrepassEnabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TEXTURE_PREPASS");
		return value == nullptr || std::strtoul(value, nullptr, 10) != 0;
	}();
	return enabled;
}

constexpr size_t   PrepassTextures = 64;
constexpr uint32_t NoMemoSlot      = UINT32_MAX;

// Fills the memo slot of each texture (NoMemoSlot: not computed) and returns the textures whose kept image was
// replayed: from its KYTY_TEXTURE_SLOT_MEMO slot when that still matches, else from its memo entry, only
// one without color metadata (FindImage does nothing else for it). Holds until an image or an entry changes.
uint64_t ReplayStageTextures(TextureCache& cache, std::span<const ShaderRecompiler::IR::ImageResource> resources,
                             std::span<const ShaderRecompiler::IR::DescriptorValue> values,
                             std::span<const PreparedBindings::ImageSlotMemo>       slots,
                             std::array<uint32_t, PrepassTextures>&                 memo_slots) {
	const size_t count = resources.size();
	std::fill_n(memo_slots.begin(), count, NoMemoSlot);
	auto* const table = TextureDescMemo(false);
	if (table == nullptr) {
		return 0;
	}
	thread_local std::array<TextureCache::KeptTexture, PrepassTextures> kept;
	std::fill_n(kept.begin(), count, TextureCache::KeptTexture {});
	for (size_t i = 0; i < count; i++) {
		if (resources[i].heap) {
			continue;
		}
		if (i < slots.size() && slots[i].resource == &resources[i] && slots[i].value == values[i]) {
			kept[i] = {slots[i].id, slots[i].epoch};
			continue;
		}
		memo_slots[i]     = static_cast<uint32_t>(TextureDescMemoSlot(resources[i], values[i]));
		const auto& entry = (*table)[memo_slots[i]];
		__builtin_prefetch(&entry.value);
		__builtin_prefetch(&entry.resolved);
		__builtin_prefetch(&entry.find);
		__builtin_prefetch(&entry.stable);
	}
	for (size_t i = 0; i < count; i++) {
		if (memo_slots[i] == NoMemoSlot) {
			continue;
		}
		const auto& entry = (*table)[memo_slots[i]];
		if (entry.stable == &resources[i] && entry.valid && entry.value == values[i] &&
		    entry.find.clear.path == TextureCache::ColorClearResult::NoMeta) {
			kept[i] = {entry.find.id, entry.find.epoch};
		}
	}
	return cache.ReplayKeptTextures({kept.data(), count});
}

// After ResolveTexture: marks the memo entry it kept or stored for `resource` (owned by a program).
void MarkStableTexture(const ShaderRecompiler::IR::ImageResource& resource,
                       const ShaderRecompiler::IR::DescriptorValue& value) {
	auto* const table = TextureDescMemo(false);
	if (table == nullptr) {
		return;
	}
	auto& entry = (*table)[TextureDescMemoSlot(resource, value)];
	if (entry.valid && entry.value == value && entry.resource == resource) {
		entry.stable = &resource;
	}
}

// KYTY_RESOLVE_INPLACE=2: every field (ImageInfo has no operator==).
bool SameImageDescExact(const TextureCache::ImageDesc& a, const TextureCache::ImageDesc& b) {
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
	       x.mip_layout == y.mip_layout && std::memcmp(&x.tiling, &y.tiling, sizeof(x.tiling)) == 0 &&
	       x.tiled_slice_stride == y.tiled_slice_stride && x.first_tail_level == y.first_tail_level;
}

} // namespace

void RenderExecutor::DropTextureDescMemos() noexcept {
	g_texture_desc_memo_generation.fetch_add(1, std::memory_order_relaxed);
}

// --lod-stats: a sampled texture of the draw (see MipStatsCounter).
void RenderExecutor::NoteLodStats(const ShaderTextureResource& descriptor) {
	if (m_lod_stats && descriptor.MipStatsCntEn()) {
		auto&         counter = m_mip_stats[descriptor.MipStatsCntId()];
		const uint8_t base    = descriptor.BaseLevel();
		counter.finest_level  = std::min(counter.finest_level, base);
		if (descriptor.MinLod() > base << 8u) {
			counter.clamped = true;
		} else {
			counter.unclamped = true;
		}
	}
}

// ResolveTexture's path for a description kept in the memo, written into `out`; false, with nothing
// done, when the memo does not hold this program resource and T#. `slot` (KYTY_TEXTURE_SLOT_MEMO): filled
// when the next draw may take `out` as it is. `memo_slot`, `replayed`: what ReplayStageTextures found for it.
bool RenderExecutor::ResolveKeptTexture(const ShaderRecompiler::IR::ImageResource&   resource,
                                        const ShaderRecompiler::IR::DescriptorValue& value,
                                        TextureBinding& out, bool verify,
                                        PreparedBindings::ImageSlotMemo* slot, uint32_t memo_slot, bool replayed) {
	// ResolveTexture applies the current guest lease and decodes its DCC keys.
	if (Common::GuestMemory::base != 0) {
		return false;
	}
	auto* const table = resource.heap ? nullptr : TextureDescMemo(false);
	if (table == nullptr) {
		return false;
	}
	auto& memo = (*table)[memo_slot != NoMemoSlot ? memo_slot : TextureDescMemoSlot(resource, value)];
	// Also when replayed: in the check modes, ResolveTexture of an earlier texture may have taken the entry.
	if (memo.stable != &resource || !memo.valid || !(memo.value == value)) {
		return false;
	}
	if (verify && !(memo.resource == resource)) {
		PerfStats::Add(PerfStats::Counter::RiResourceDiffs, 1);
	}
	if (resource.atomic64 && !m_context.GetGraphics().shader_image_int64_atomics_enabled) {
		EXIT("64-bit image atomics require shaderImageInt64Atomics\n");
	}
	// Not null: the memo keeps no null T#.
	const auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(value);
	const bool storage    = resource.written;
	if (storage) {
		ValidateStorageImageResource(resource);
	}
	if (!storage) {
		NoteLodStats(descriptor);
	}
	auto&      texture_cache     = m_context.GetTextureCache();
	const auto pixel_format      = memo.resolved.pixel_format;
	const auto view_format       = memo.resolved.view_format;
	out.desc       = memo.resolved.desc;
	out.image_view = nullptr;
	out.layout     = vk::ImageLayout::eUndefined;
	out.mip_views.clear();
	auto id = [&] {
		if (replayed) {
			TextureCache::OffsetView(out.desc, texture_cache.m_slot_images[memo.find.id]);
			return memo.find.id;
		}
		PerfStats::ScopedTimer find_timer(PerfStats::Counter::BindFindImageNs, PerfStats::SrtProfEnabled());
		return texture_cache.FindImage(out.desc, false, &memo.find);
	}();
	out.image_id = id;
	if (!id) {
		out.layout = vk::ImageLayout::eGeneral;
		return true;
	}
	auto* image = &texture_cache.GetImage(id);
	if (image->depth_id) {
		id    = image->depth_id;
		image = &texture_cache.GetImage(id);
	} else if (image->info.IsDepth()) {
		if (storage) {
			EXIT("depth target cannot be bound as a storage image\n");
		}
		if (!ValidateSampledDepthBinding(m_context, resource, descriptor, *image, pixel_format,
		                                 out.desc.info.data.size)) {
			out = {.layout = vk::ImageLayout::eGeneral};
			return true;
		}
	} else if (storage) {
		ValidateStorageColorView(image->info.pixel_format, view_format, descriptor.DstSelXYZW());
	} else {
		out.desc.view_info.format = SampledViewFormat(m_context.GetGraphics(), out.desc.info.guest_format,
		                                              pixel_format, resource.skip_degamma);
		(void)SelectSampledColorView(image->info.pixel_format, out.desc.view_info.format,
		                             descriptor.DstSelXYZW());
	}
	// The slot keeps the value of the texture it held before.
	out.first_sample = ReadsFirstSample(resource, out.desc);
	if (out.first_sample && image->info.IsDepth()) {
		NoteDepthFirstSample();
	}
	out.image_id = id;
	// A color metadata clear is checked at every bind, and a stencil plane binds its depth owner. The view
	// offset FindImage gives a part of a depth image depends on the stencil range of its last depth
	// target, which changes without the epoch (FindDepthTarget): only the whole image is kept.
	if (slot != nullptr && !storage && !out.first_sample && memo.find.id == id &&
	    (!image->info.IsDepth() || image->info.data == out.desc.info.data) &&
	    memo.find.clear.path == TextureCache::ColorClearResult::NoMeta) {
		*slot = {.resource = &resource, .value = value, .id = id, .epoch = memo.find.epoch};
	}
	return true;
}

static bool ResolveTextureDesc(const RenderContext& context,
                               const ShaderRecompiler::IR::ImageResource& resource,
                               const ShaderTextureResource& descriptor, ResolvedTextureDesc& out) {
	const bool storage         = resource.written;
	const auto address         = descriptor.Base40();
	const auto width           = static_cast<uint32_t>(descriptor.Width5()) + 1u;
	const auto height          = static_cast<uint32_t>(descriptor.Height5()) + 1u;
	const auto base_level      = descriptor.BaseLevel();
	const auto last_level      = descriptor.LastLevel();
	const auto type            = TextureType(descriptor);
	const bool multisampled    = IsMultisampledTexture(type);
	const auto max_mip         = resource.r128 ? last_level : descriptor.MaxMip();
	const auto physical_levels = multisampled ? 1u : static_cast<uint32_t>(max_mip) + 1u;
	// IMAGE_STORE addresses BASE_LEVEL; only IMAGE_STORE_MIP selects other view mips.
	const bool single_storage_mip =
	    storage && resource.mip_mode != ShaderRecompiler::IR::ImageMipMode::Dynamic;
	auto view_levels = multisampled || single_storage_mip
	                       ? 1u
	                       : static_cast<uint32_t>(last_level - base_level) + 1u;
	auto levels =
	    multisampled ? 1u : std::max(physical_levels, base_level + view_levels);
	const auto tile       = descriptor.TileMode();
	const bool depth_tile = tile == Prospero::TileMode::kDepth;
	const bool msaa_tile  = depth_tile || tile == Prospero::TileMode::kRenderTarget;
	if ((!multisampled && base_level > last_level) ||
	    (multisampled &&
	     (base_level != 0 || last_level == 0 || last_level > 3 || max_mip != last_level ||
	      !msaa_tile || (descriptor.MsaaDepth() && !depth_tile)))) {
		EXIT("unsupported texture mip view: base=%u last=%u levels=%u max=%u type=%u tile=%u "
		     "class=%u numeric=%u dimension=%u mip_mode=%u read=%d written=%d "
		     "dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
		     base_level, last_level, levels, descriptor.MaxMip(),
		     static_cast<uint32_t>(descriptor.Type()), static_cast<uint32_t>(tile),
		     static_cast<uint32_t>(resource.resource_class),
		     static_cast<uint32_t>(resource.numeric_class),
		     static_cast<uint32_t>(resource.dimension), static_cast<uint32_t>(resource.mip_mode),
		     resource.read, resource.written, descriptor.fields[0], descriptor.fields[1],
		     descriptor.fields[2], descriptor.fields[3], descriptor.fields[4], descriptor.fields[5],
		     descriptor.fields[6], descriptor.fields[7]);
	}
	const auto samples = multisampled ? 1u << last_level : 1u;
	const auto depth          = static_cast<uint32_t>(descriptor.Depth()) + 1u;
	const auto format         = ShaderRecompiler::IR::ReadsDepthBits(resource)
	                                ? Prospero::BufferFormat::k16UNorm
	                                : ShaderRecompiler::IR::CompareFormat(resource, descriptor.Format());
	const auto surface_format = TextureGetSurfaceFormatInfo(format);
	const bool sampled_numeric_class =
	    storage || resource.numeric_class ==
	                   Prospero::SampledTextureNumericClass(Prospero::RemapTextureFormat(format));
	if (!storage && resource.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled &&
	    !sampled_numeric_class) {
		EXIT("sampled image numeric class mismatch: numeric=%u format=%u addr=0x%016" PRIx64 "\n",
		     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(format), address);
	}

	const bool    volume       = type == Prospero::ImageType::kColor3D;
	const bool    layered      = type == Prospero::ImageType::kColor1DArray ||
	                             type == Prospero::ImageType::kColor2DArray ||
	                             type == Prospero::ImageType::kColor2DMsaaArray;
	auto          image_layers = layered ? depth : 1u;
	// A cube holds six faces even when DEPTH, its last face slice, ends before them (Teardown's
	// sky cube has DEPTH 0).
	if (descriptor.Type() == Prospero::ImageType::kCube) {
		image_layers = std::max(image_layers, 6u);
	}
	auto          view_base    = static_cast<uint32_t>(base_level);
	const auto pixel_format = SampledDepthCompareFormat(format, resource.depth_compare).value_or(surface_format.vk_format);
	const auto raw_sint_format = ShaderRecompiler::IR::RawSignedStorageFormat(resource, format);
	const auto storage_view_format = resource.atomic64 ? vk::Format::eR64Uint
	                                 : storage && resource.atomic ? vk::Format::eR32Uint
	                                 : raw_sint_format != Prospero::BufferFormat::kInvalid
	                                     ? VulkanFormat(raw_sint_format)
	                                     : SrgbUnormViewFormat(pixel_format);
	const auto view_format         = storage && storage_view_format != vk::Format::eUndefined
	                                     ? storage_view_format
	                                     : pixel_format;
	const auto block_bytes         = Prospero::BlockCompressedBytesPerBlock(format);
	const bool meta_compress       = block_bytes == 0 && !resource.r128 && descriptor.MetaCompress();
	auto& desc = out.desc;
	desc       = {};
	desc.info.data         = {address, 0};
	desc.info.pixel_format = pixel_format;
	desc.info.guest_format = format;
	desc.info.type         = TextureBaseType(type);
	desc.info.extent       = {width, height, volume ? depth : 1u};
	desc.info.resources    = {levels, image_layers};
	desc.info.bytes_per_block =
	    block_bytes != 0 ? block_bytes : Prospero::NumBytesPerElement(format);
	desc.info.samples   = samples;
	desc.info.tile_mode = tile;
	if (meta_compress && tile != Prospero::TileMode::kDepth) {
		desc.info.metadata.kind = ImageMetadataKind::Dcc;
	}
	if (levels > physical_levels) {
		if (!ResolveTextureMipView(desc.info, physical_levels,
		                           meta_compress, view_levels,
		                           view_base)) {
			if (base_level >= physical_levels) {
				static std::atomic<uint32_t> binds {0};
				NoteImpossibleTexture(context, binds, "whose mips have no storage", descriptor);
				return false;
			}
			// The layout stores no mip past MAX_MIP here, so a view starting in the chain ends at
			// MAX_MIP; dynamic-mip shaders still count mips up to LAST_LEVEL and get null views there.
			if (resource.mip_mode == ShaderRecompiler::IR::ImageMipMode::Dynamic &&
			    !context.GetGraphics().null_descriptor_enabled) {
				EXIT("unsupported texture mip view changes physical layout: base=%u last=%u "
				     "max=%u extent=%ux%ux%u tile=%u\n",
				     base_level, last_level, max_mip, width, height, depth,
				     static_cast<uint32_t>(tile));
			}
			view_levels                = physical_levels - base_level;
			desc.info.resources.levels = physical_levels;
			desc.info.data.size        = 0;
			desc.info.UpdateSize();
		}
	} else {
		desc.info.UpdateSize();
	}
	// Image heaps keep the descriptors of unmapped textures, which PS5 never samples, whatever
	// their layout.
	if (resource.heap && !context.IsMapped(address, desc.info.data.size)) {
		return false;
	}
	// A texture with no mapped byte binds nothing (one was seen at 0x600, misaligned).
	// shortcut: a description memoized while mapped keeps resolving after an unmap, as before;
	// check again on memo hits if a game samples a texture after unmapping it.
	// Only with null descriptors: without them a null binding cannot be written (MoltenVK).
	if (context.GetGraphics().null_descriptor_enabled && desc.info.data.size != 0 &&
	    !context.IsAnyMapped(address, desc.info.data.size)) {
		return false;
	}
	const auto alignment = desc.info.DataAlignment();
	EXIT_NOT_IMPLEMENTED(desc.info.data.size == 0 || alignment == 0);
	if ((address & (static_cast<uint64_t>(alignment) - 1u)) != 0) {
		static std::atomic<uint32_t> binds {0};
		NoteImpossibleTexture(context, binds, "at an address its tiling cannot start at", descriptor);
		return false;
	}
	if (storage) {
		if (!IsCanonicalTextureEncoding(descriptor, resource.r128)) {
			static std::atomic<uint32_t> binds {0};
			NoteImpossibleTexture(context, binds, "whose words encode no storage texture", descriptor);
			return false;
		}
		ValidateStorageTexture(resource, descriptor, desc.info.data.size);
	}
	if (meta_compress && tile != Prospero::TileMode::kDepth) {
		TileSizeAlign metadata_size {};
		(void)TileGetDccSize(width, height, volume ? depth : image_layers,
		                     desc.info.bytes_per_block, physical_levels, tile, metadata_size,
		                     std::countr_zero(samples));
		desc.info.metadata.range         = {descriptor.MetaAddr() << 8u, metadata_size.size};
		desc.info.metadata.dcc_alpha_msb = descriptor.DccAlphaPos();
		// As with unmapped texels, a heap entry with an unusable DCC range stays null.
		if (!desc.info.metadata.ValidColorRange()) {
			if (!resource.heap) {
				static std::atomic<uint32_t> binds {0};
				NoteImpossibleTexture(context, binds, "whose metadata lies outside guest memory",
				                      descriptor);
			}
			return false;
		}
	}
	desc.view_info = TextureViewInfo(resource, descriptor, view_format, surface_format, storage,
	                                 view_levels, desc.info.resources.layers);
	desc.view_info.base_level = view_base + resource.view_min_level;
	desc.type = storage ? TextureCache::BindingType::Storage : TextureCache::BindingType::Texture;
	desc.heap = resource.heap;
	out.pixel_format      = pixel_format;
	out.view_format       = view_format;
	return true;
}

LibKernel::Memory::DirectCpuStatus RenderExecutor::PrepareGuestComputeResources(const ComputeCpuSnapshot& cpu,std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch>& out,std::vector<GuestComputeWrite>& writes,GuestRange borrowed,bool overwrite_borrowed) {
 using namespace LibKernel::Memory;
 const auto info=cpu.SpecializedResourceInfo();
 if(cpu.has_address_writes) return GpuCodeRefuse("compute.resources.address_writes","none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
 if(cpu.scratch_dwords) return GpuCodeRefuse("compute.resources.scratch","none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
 if(!cpu.code || !ComputeCodeSnapshotCurrent(*cpu.code)) return GpuCodeRefuse("compute.resources.code_snapshot","none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
 const std::array<GuestResourceStage,1> stages{{{&info,&cpu.resources}}};
 std::vector<GuestRange> fixed_reads;
 if(!borrowed.Empty()) {
  fixed_reads.push_back({cpu.code->guest_address,cpu.code->code.size()*sizeof(uint32_t)});
  for(const auto& read:cpu.projected_reads) fixed_reads.push_back({read.address,read.Bytes().size()});
 }
 const auto status=PrepareGuestResourceBatch(stages,fixed_reads,out,writes,true,false,borrowed,overwrite_borrowed);
 if(status!=DirectCpuStatus::Ready) return status;
 if(!out) return GpuCodeRefuse("compute.resources.empty","none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
 for(const auto& read:fixed_reads) if(!out->ContainsReadOnlyBacking(read.address,read.size))
  return GpuCodeRefuse("compute.resources.borrowed_snapshot_range","address,size",{read.address,read.size});
 return DirectCpuStatus::Ready;
}
// A native output stays GPU-only under the watch of its own pages: a CPU read through another view of the same bytes would
// miss it. The written ranges are derived as PrepareGuestResourceBatch leases them; anything it would not lease refuses.
bool RenderExecutor::NativeOutputViewsUnique(const ComputeCpuSnapshot& cpu) {
#if defined(KYTY_FEX_GUEST)
 const auto info=cpu.SpecializedResourceInfo();
 const auto& resources=cpu.resources;
 if(resources.buffers.size()!=info.buffers.size() || resources.images.size()!=info.images.size()) return false;
 for(size_t i=0;i<info.buffers.size();++i) {
  const auto& resource=info.buffers[i];
  if(!resource.written) continue;
  const auto descriptor=DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);auto size=descriptor.GetSize();
  if(size && !descriptor.Stride() && descriptor.OutOfBounds()==2 && !resource.scalar) size=std::max(size,uint64_t(resource.max_byte_extent));
  if(!descriptor.Base48() || !size) continue;
  if(descriptor.NumRecords()==UINT32_MAX || resource.indirect_root!=ShaderRecompiler::IR::BufferResource::NoIndirectBuffer ||
     resource.image_alias!=ShaderRecompiler::IR::BufferResource::NoImageAlias || !LibKernel::Memory::SingleCpuGpuView(descriptor.Base48(),size)) return false;
 }
 for(size_t i=0;i<info.images.size();++i) {
  const auto& resource=info.images[i];
  if(!resource.written) continue;
  if(resource.heap) return false;
  const auto descriptor=DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
  if(descriptor.IsNull()) continue;
  ResolvedTextureDesc resolved;
  if(!ResolveTextureDesc(m_context,resource,descriptor,resolved) ||
     !LibKernel::Memory::SingleCpuGpuView(resolved.desc.info.data.address,resolved.desc.info.data.size)) return false;
 }
 return true;
#else
 (void)cpu;
 return false;
#endif
}
// One lease batch over every stage's buffers and images plus fixed reads (vertex fetch). No request
// leaves out null and Ready: such a draw needs no scope.
LibKernel::Memory::DirectCpuStatus RenderExecutor::PrepareGuestResourceBatch(std::span<const GuestResourceStage> stages,std::span<const GuestRange> fixed_reads,std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch>& out,std::vector<GuestComputeWrite>& writes,bool retry_texture_lock,bool has_index,GuestRange borrowed,bool overwrite_borrowed,std::span<const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>> retained_writers) {
 using namespace LibKernel::Memory;
 const auto refuse=[](const char* why,DirectCpuStatus status=DirectCpuStatus::UnsupportedDomain) { return GpuCodeRefuse(why,"none",{},nullptr,nullptr,status); };
 out=nullptr;
 std::vector<DirectGpuResourceRequest> requests;
 std::vector<ResolvedTextureDesc> images;
 bool matched_borrow=false,matched_overwrite=false;
 enum class RequestKind : uint8_t { Fetch,Index,Buffer,Image,Dcc };
 constexpr const char* KindName[]{"fetch","index","buffer","image","dcc"};
 std::vector<RequestKind> kinds;
 const auto draw_root=m_guest_clears ? GuestDrawPm4Root() : nullptr;
 const auto add=[&](uint64_t address,uint64_t size,bool read,bool written,RequestKind kind,bool depth_array_read=false) {
  const bool image=kind==RequestKind::Image;
  const auto limit=depth_array_read ? DirectGpuDepthArrayReadSize : (image ? DirectGpuResourceSpanLimit : DirectGpuDrawSpanLimit);
  if(!GuestRange{address,size}.Valid() || (address|size)%4 || size>limit || requests.size()==GpuCodeAliasLimit) return false;
  requests.push_back({address,size,written ? (read ? DirectGpuResourceAccess::ReadWrite : DirectGpuResourceAccess::Write) : DirectGpuResourceAccess::Read});
  requests.back().depth_array_read=depth_array_read;
  kinds.push_back(kind);return true;
 };
 writes.clear();
 for(const auto& range:fixed_reads) {
  // Vertex fetch sizes are element-granular; the cache footprint below widens to its pages.
  const GuestRange aligned{range.address&~uint64_t(3),((range.End()+3)&~uint64_t(3))-(range.address&~uint64_t(3))};
  const auto kind=has_index && &range==&fixed_reads.back() ? RequestKind::Index : RequestKind::Fetch;
  if(!add(aligned.address,aligned.size,true,false,kind)) return refuse("draw.resources.vertex_range");
  images.emplace_back();
 }
 for(const auto& stage:stages) {
 const auto& info=*stage.info;const auto& resources=*stage.resources;
 if(info.uses_dma && !GuestDmaProbe()) return refuse("compute.resources.dma");
 if(info.uses_gds && !(stage.pixel_gds_append && info.UsesOnlyGdsAppend())) return refuse("compute.resources.gds");
 if(info.uses_image_heap) return refuse("compute.resources.image_heap");
 if(resources.buffers.size()!=info.buffers.size() || resources.images.size()!=info.images.size()) return refuse("compute.resources.snapshot_shape");
 for(size_t i=0;i<info.buffers.size();++i) {
  const auto& resource=info.buffers[i];const auto descriptor=DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);auto size=descriptor.GetSize();
  if(size && !descriptor.Stride() && descriptor.OutOfBounds()==2 && !resource.scalar) size=std::max(size,uint64_t(resource.max_byte_extent));
  if(!descriptor.Base48() || !size) continue;
  const auto alignment=m_context.GetGraphics().StorageMinAlignment();const auto limit=m_context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange;
  if(!alignment || alignment>256 || size>limit || alignment-1>limit-size) return refuse("compute.resources.buffer_alignment_or_range");
  if(descriptor.NumRecords()==UINT32_MAX || resource.indirect_root!=ShaderRecompiler::IR::BufferResource::NoIndirectBuffer || resource.image_alias!=ShaderRecompiler::IR::BufferResource::NoImageAlias || !add(descriptor.Base48(),size,resource.read,resource.written,RequestKind::Buffer)) return refuse("compute.resources.buffer_domain");
  if(resource.atomic) requests.back().pm4_exact_read=false;
  const auto end=descriptor.Base48()+size;
  if(draw_root && resource.read && !resource.written && !resource.atomic && size==DirectGpuDrawPm4BufferSize &&
     end%TRACKER_PAGE_SIZE==draw_root->GuestAddress()%TRACKER_PAGE_SIZE && (descriptor.fields[1]&0xffff0000u)==0x00010000u &&
     descriptor.fields[3]==0x30005004u) {
   // A later draw may still use the buffer immediately before an earlier retained root.
   auto& neighbor=requests.back().staged_before_draw_root;
   if(end==draw_root->GuestAddress()) neighbor=draw_root;
   else if(const auto found=FindRetainedDirectPm4Root(end,neighbor);found!=DirectCpuStatus::Ready) return found;
  }
  images.emplace_back();if(resource.written) writes.push_back({descriptor.Base48(),size,false});
 }
 for(size_t i=0;i<info.images.size();++i) {
  const auto& resource=info.images[i];const auto descriptor=DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
  if(resource.heap || resource.atomic64) return GpuCodeRefuse("compute.resources.image_heap_or_atomic64","heap,atomic64,read,written",{uint64_t(resource.heap),uint64_t(resource.atomic64),uint64_t(resource.read),uint64_t(resource.written)});
  if(descriptor.IsNull()) continue;
  ResolvedTextureDesc resolved;if(!ResolveTextureDesc(m_context,resource,descriptor,resolved)) return refuse("compute.resources.image_description");
  const auto& image_info=resolved.desc.info;
  // shape: stencil | depth<<1 | read<<2 | written<<3 | samples<<8 | levels<<16 | layers<<32.
  // A read DCC image also leases its metadata; ResolveTexture binds it without metadata once every key is uncompressed.
  // ResolveTextureDesc keeps no metadata for a kDepth tile: a T# that reads HTile (MetaCompress, as for DCC) may hold a clear
  // that only HTile encodes, and the guest plane would then be sampled without that expansion. Bits 0-7 are the mip stats id.
  if(const auto control=descriptor.fields[6]&0x00ffffffu;!resource.r128 && descriptor.MetaCompress() && (image_info.IsDepth() || descriptor.TileMode()==Prospero::TileMode::kDepth)) return GpuCodeRefuse("compute.resources.image_depth_htile","address,size,metadata_control,metadata_address,tile_mode",{image_info.data.address,image_info.data.size,control,uint64_t(descriptor.MetaAddr())<<8u,uint64_t(descriptor.TileMode())});
  const char* shape=TextureCache::GuestImageShapeRefusal(image_info,resource.written);
  if(shape) return GpuCodeRefuse(shape,"metadata_kind,shape,guest_format,tile_mode,address,size,extent,metadata_address,metadata_size,view_format",{uint64_t(image_info.metadata.kind),uint64_t(image_info.HasStencil())|uint64_t(image_info.IsDepth())<<1|uint64_t(resource.read)<<2|uint64_t(resource.written)<<3|uint64_t(image_info.samples)<<8|uint64_t(image_info.resources.levels&0xffff)<<16|uint64_t(image_info.resources.layers)<<32,uint64_t(image_info.guest_format),uint64_t(image_info.tile_mode),image_info.data.address,image_info.data.size,uint64_t(image_info.extent.width)|uint64_t(image_info.extent.height)<<20|uint64_t(image_info.extent.depth)<<40,image_info.metadata.range.address,image_info.metadata.range.size,uint64_t(resolved.view_format)});
  const auto& view=resolved.desc.view_info;
  const bool depth_array_read=(!m_guest_clears || stage.pixel) && resource.read && !resource.written && !resource.r128 && resource.depth_compare &&
      resource.resource_class==ShaderRecompiler::IR::ImageResourceClass::Sampled &&
      descriptor.Type()==Prospero::ImageType::kColor2DArray && !descriptor.MetaCompress() &&
      image_info.guest_format==Prospero::BufferFormat::k32Float && image_info.pixel_format==vk::Format::eD32Sfloat &&
      image_info.tile_mode==Prospero::TileMode::kDepth && !image_info.HasStencil() && !image_info.HasMetadata() &&
      image_info.extent==vk::Extent3D{1536,1536,1} && image_info.resources.layers==16 && image_info.samples==1 &&
      image_info.resources.levels==1 && image_info.data.size==DirectGpuDepthArrayReadSize &&
      view.type==vk::ImageViewType::e2DArray && view.base_layer==0 && view.layer_count==16 &&
      view.base_level==0 && view.level_count==1;
  // The draw's read-only depth attachment, sampled through its image (ResolveTexture): its target lease holds the plane once GPU_READ is granted.
  if(m_guest_clears && m_guest_draw_resources && m_guest_depth_sampled_image &&
     IsSampledDepthAttachmentPlane(resource,descriptor,resolved.desc,m_guest_depth_sampled_info)) {
   const auto& target=m_guest_depth_sampled_info;
   const auto lease=std::ranges::find_if(*m_guest_draw_resources,[&](const auto& held) { return held.Access()==DirectCpuAccess::GpuDrawWriteSpan && held.GuestAddress()==target.data.address && held.Width()==target.data.size; });
   if(lease!=m_guest_draw_resources->end()) {
    if(!m_guest_depth_sampled_read) m_guest_depth_sampled_read=QueryDirectGpuDrawLeaseRead(*lease);
    const auto readable=*m_guest_depth_sampled_read;
    if(readable==DirectCpuStatus::RetryMutation || readable==DirectCpuStatus::RetryAuthority) { m_guest_depth_sampled_read.reset();return refuse("draw.depth_sampled.read",readable); }
    // The query records its own refusal site; falling back to the batch would hide it behind gpu_resource.live_lease.
    if(readable!=DirectCpuStatus::Ready) return readable;
    // No aspect is written or cleared: FinishGuestDrawResources must not publish the present S8 plane either.
    if(target.HasStencil()) m_guest_stencil_unwritten=target.stencil.address;
    continue;
   }
  }
  if(!borrowed.Empty() && image_info.data==borrowed) {
   const bool sampled=resource.read && !resource.written && resource.resource_class==ShaderRecompiler::IR::ImageResourceClass::Sampled;
   const bool storage=overwrite_borrowed && resource.written && !resource.read && !matched_overwrite &&
                      resource.resource_class==ShaderRecompiler::IR::ImageResourceClass::Storage;
   if((!sampled && !storage) || (!resource.r128 && descriptor.MetaCompress()) ||
      !m_context.GetTextureCache().CanBorrowRetainedGuestImage(resolved.desc))
    return refuse("compute.resources.borrowed_view");
   matched_borrow=true;
   matched_overwrite|=storage;
   continue;
  }
  if(!add(image_info.data.address,image_info.data.size,resource.read,resource.written,RequestKind::Image,depth_array_read)) {
   const auto pair=[&](size_t word) { return uint64_t(descriptor.fields[word+1])<<32 | descriptor.fields[word]; };
   return GpuCodeRefuse("compute.resources.image_range",
      "address,size,requests,image_index,access,view_layers,words01,words23,words45,words67",
      {image_info.data.address,image_info.data.size,requests.size(),i,
       uint64_t(resource.read)|uint64_t(resource.written)<<1|uint64_t(resource.r128)<<2|uint64_t(resource.depth_compare)<<3,
       uint64_t(view.base_layer)<<32|view.layer_count,pair(0),pair(2),pair(4),pair(6)});
  }
  images.push_back(resolved);if(resource.written) writes.push_back({resolved.desc.info.data.address,resolved.desc.info.data.size,true});
  if(image_info.HasMetadata()) {
   const auto range=image_info.metadata.range;
   if(!add(range.address,range.size,true,resource.written,RequestKind::Dcc)) return GpuCodeRefuse("compute.resources.image_dcc_range","address,size,requests",{range.address,range.size,requests.size()});
   images.emplace_back();
   if(resource.written) writes.push_back({range.address,range.size,false,true});
   // ResolveTexture copies sampled draw keys from backing, so they do not need a buffer-cache footprint.
   if(resource.read && !resource.written && image_info.metadata.kind==ImageMetadataKind::Dcc &&
      !((range.address|range.size)&0xfffu) && m_guest_clears) {
    requests.back().sampled_draw_dcc=true;
    for(const auto& plan:*m_guest_clears) {
     const auto target=plan.source.metadata.range;
     if(!plan.ready || plan.source.metadata.kind!=ImageMetadataKind::Dcc || ((target.address|target.size)&0xfffu)) continue;
     const auto shares_page=[](GuestRange left,GuestRange right) {
      return left.End()<=right.address && (left.End()-1)/TRACKER_PAGE_SIZE==right.address/TRACKER_PAGE_SIZE;
     };
     if(shares_page(range,target) || shares_page(target,range)) {
      requests.back().shared_draw_dcc_keys=&plan.keys;
     requests.back().pm4_exact_read=false;
      break;
     }
    }
   }
  }
 }
 }
 if(!borrowed.Empty() && !matched_borrow) return refuse("compute.resources.borrowed_absent");
 if(overwrite_borrowed && (!matched_overwrite || !writes.empty())) return refuse("compute.resources.borrowed_overwrite");
 if(requests.empty()) return DirectCpuStatus::Ready;
 if(!m_context.GetCommandScheduler().NoPrivateCallbacksGuest() || !m_context.GetGraphics().release_waits_for_submission_fence) return refuse("compute.resources.callbacks_or_fence");
 auto logical=requests;
 for(auto& request:requests) request.pm4_exact_read=false;
 const auto span_limit=std::any_of(logical.begin(),logical.end(),[](const auto& request) { return !request.depth_array_read && request.size>DirectGpuDrawSpanLimit; }) ? DirectGpuResourceSpanLimit : DirectGpuDrawSpanLimit;
 const auto can_cover=[](const DirectGpuResourceRequest& request,GuestRange range,uint64_t limit) {
  return range.Valid() && (request.depth_array_read ? range.address==request.address && range.size==request.size : range.size<=limit);
 };
 const auto union_limit=m_guest_clears ? span_limit : DirectGpuResourceSpanLimit;
 // Close the complete batch before any CreateBuffer/FindImage/JoinOverlap effect.
 const auto plan=[&]() -> DirectCpuStatus {
 for(auto& request:requests) { if(request.ExactFootprint()) continue; const auto range=m_context.GetBufferCache().PlanGuestComputeFootprint(request.address,request.size);if(!can_cover(request,range,span_limit)) return refuse("compute.resources.cache_footprint");request.address=range.address;request.size=range.size; }
 for(size_t pass=0;pass<requests.size();++pass) {
  bool changed=false;
  for(size_t i=0;i<requests.size();++i) for(size_t j=0;j<i;++j) if(!requests[i].ExactFootprint() && !requests[j].ExactFootprint() && requests[i].address<requests[j].address+requests[j].size && requests[j].address<requests[i].address+requests[i].size) {
   const auto begin=std::min(requests[i].address,requests[j].address),end=std::max(requests[i].address+requests[i].size,requests[j].address+requests[j].size);
   if(!can_cover(requests[i],{begin,end-begin},union_limit) || !can_cover(requests[j],{begin,end-begin},union_limit))
    return GpuCodeRefuse("compute.resources.cache_union_limit","left_address,left_size,left_kind,right_address,right_size,right_kind,union_address,union_size,limit,depth_mask",
        {requests[i].address,requests[i].size,uint64_t(kinds[i]),requests[j].address,requests[j].size,uint64_t(kinds[j]),begin,end-begin,union_limit,uint64_t(requests[i].depth_array_read)|(uint64_t(requests[j].depth_array_read)<<1)});
   changed|=requests[i].address!=begin || requests[j].address!=begin || requests[i].size!=end-begin || requests[j].size!=end-begin;
   requests[i].address=requests[j].address=begin;requests[i].size=requests[j].size=end-begin;
  }
  if(!changed) break;
  if(pass+1==requests.size()) return refuse("compute.resources.cache_union_unclosed");
 }
 return DirectCpuStatus::Ready;
 };
 auto planned=plan();
 if(planned!=DirectCpuStatus::Ready) return planned;
 auto owner=std::make_shared<DirectGpuResourceBatch>();
 GpuCodeRefusal acquire_refusal{};
 DirectCpuStatus acquired;
  {
   const GpuCodeRefusalScope scope(acquire_refusal);
   const auto* deferred_label=!borrowed.Empty() && m_context.m_retained_guest_label ? &m_context.m_retained_guest_label->lease : nullptr;
   acquired=AcquireDirectGpuResourceBatch(requests,*owner,logical,deferred_label,retained_writers);
  }
 if(acquired!=DirectCpuStatus::Ready) {
  const std::string_view site=acquire_refusal.site ? acquire_refusal.site : "";
  if(m_guest_clears && (site=="pm4_prefix.tail.pm4_virtual" || site=="pm4_prefix.tail.pm4_physical" ||
                          site=="gpu_resource.pm4_overlap_virtual" || site=="gpu_resource.pm4_overlap_physical")) {
   const auto root=draw_root ? draw_root->GuestAddress() : 0;
   const auto root_size=draw_root ? draw_root->Commands().size_bytes() : 0;
   for(size_t i=0;i<requests.size();++i) {
    const auto& request=requests[i];
    const auto& reported=site.starts_with("gpu_resource.") ? logical[i] : request;
    if(reported.address!=acquire_refusal.details[0] || reported.size!=acquire_refusal.details[1]) continue;
    std::fprintf(stderr,"GUEST_DRAW_PM4_RESOURCE root=%llx+%zx kind=%s request=%zu logical=%llx+%llx planned=%llx+%llx access=%u staged=%u\n",
        static_cast<unsigned long long>(root),root_size,KindName[unsigned(kinds[i])],i,
        static_cast<unsigned long long>(logical[i].address),static_cast<unsigned long long>(logical[i].size),
        static_cast<unsigned long long>(request.address),static_cast<unsigned long long>(request.size),
        unsigned(request.access),unsigned(bool(request.staged_before_draw_root)));
   }
  }
  return acquire_refusal.site ?
      GpuCodeRefuse(acquire_refusal.site,acquire_refusal.fields,acquire_refusal.details,acquire_refusal.literal,acquire_refusal.inventory_branch,acquired) : acquired;
 }
 const auto admitted=owner->Requests();
 const bool exact_pm4=std::ranges::any_of(admitted,&DirectGpuResourceRequest::pm4_exact_read);
 for(size_t i=0;i<admitted.size();++i) {
  const auto& request=admitted[i];
  if(request.pm4_exact_read || owner->CanonicalAddress(request.address,request.size)) continue;
  DirectGpuAliasFailure failure{};
  (void)owner->CanonicalAddress(request.address,request.size,&failure);
  const auto* keys=request.shared_draw_dcc_keys;
  std::fprintf(stderr,"GUEST_RESOURCE_ALIAS_UNION request=%zu kind=%s reason=%s logical=%llx+%llx planned=%llx+%llx union_phys=%llx+%llx shared_target=%llx+%llx\n",
      i,KindName[unsigned(kinds[i])],failure.physical_size ? "no_covering_anchor" : "no_source",
      (unsigned long long)logical[i].address,(unsigned long long)logical[i].size,
      (unsigned long long)request.address,(unsigned long long)request.size,
      (unsigned long long)failure.physical_begin,(unsigned long long)failure.physical_size,
      (unsigned long long)(keys ? keys->GuestAddress() : 0),(unsigned long long)(keys ? keys->Width() : 0));
  for(size_t j=0;j<admitted.size();++j) if(failure.members[j]) {
   const auto* shared=admitted[j].shared_draw_dcc_keys;
   std::fprintf(stderr,"GUEST_RESOURCE_ALIAS_MEMBER request=%zu kind=%s access=%u logical=%llx+%llx planned=%llx+%llx phys=%llx+%llx shared_target=%llx+%llx\n",
       j,KindName[unsigned(kinds[j])],unsigned(admitted[j].access),(unsigned long long)logical[j].address,(unsigned long long)logical[j].size,
       (unsigned long long)admitted[j].address,(unsigned long long)admitted[j].size,(unsigned long long)*failure.members[j],(unsigned long long)admitted[j].size,
       (unsigned long long)(shared ? shared->GuestAddress() : 0),(unsigned long long)(shared ? shared->Width() : 0));
  }
  return refuse("compute.resources.alias_union_unrepresentable");
 }
 for(size_t i=0;i<admitted.size();++i) for(size_t j=0;j<i;++j) if(owner->StorageOverlaps(i,j)) {
  if(admitted[i].pm4_exact_read!=admitted[j].pm4_exact_read)
   return refuse("gpu_resource.pm4_shared_cache_page",DirectCpuStatus::CoherenceUnavailable);
  const bool image=kinds[i]==RequestKind::Image;
  if(image!=(kinds[j]==RequestKind::Image)) {
   // The cache footprint can widen a texture and its neighbouring buffers into one storage span. Read on both sides, both
   // copies come from the same guest bytes, which the clean checks below require for every alias in both caches; any
   // writer of that storage meets this pair check itself. DCC keys stay refused: the draw may write them. Retained writers
   // stay refused too: the texture clean check below skips their images.
   const auto other=image ? kinds[j] : kinds[i];
   const bool read_only=logical[i].access==DirectGpuResourceAccess::Read && logical[j].access==DirectGpuResourceAccess::Read;
   const bool shared_bytes=logical[i].address<logical[j].address+logical[j].size && logical[j].address<logical[i].address+logical[i].size;
   if(read_only && other!=RequestKind::Dcc && retained_writers.empty()) {
    if(static std::atomic<uint32_t> traced{0};traced.fetch_add(1,std::memory_order_relaxed)<32)
     std::fprintf(stderr,"GUEST_RESOURCE_BUFFER_IMAGE_READ request_i=%zu kind_i=%s logical_i=%llx+%llx planned_i=%llx+%llx request_j=%zu kind_j=%s logical_j=%llx+%llx planned_j=%llx+%llx shared_bytes=%u\n",
         i,KindName[unsigned(kinds[i])],(unsigned long long)logical[i].address,(unsigned long long)logical[i].size,(unsigned long long)admitted[i].address,(unsigned long long)admitted[i].size,
         j,KindName[unsigned(kinds[j])],(unsigned long long)logical[j].address,(unsigned long long)logical[j].size,(unsigned long long)admitted[j].address,(unsigned long long)admitted[j].size,unsigned(shared_bytes));
    continue;
   }
   return GpuCodeRefuse("compute.resources.buffer_image_alias",
       "request_i,request_j,kind_i,kind_j,access_i,access_j,address_i,size_i,address_j,size_j",
       {i,j,uint64_t(kinds[i]),uint64_t(kinds[j]),uint64_t(logical[i].access),uint64_t(logical[j].access),
        logical[i].address,logical[i].size,logical[j].address,logical[j].size});
  }
  if(image) { auto a=images[i],b=images[j];a.desc.info.data.address=owner->CanonicalAddress(logical[i].address,logical[i].size);b.desc.info.data.address=owner->CanonicalAddress(logical[j].address,logical[j].size);
   if(!GuestComputeImageAliasesCompatible(a,b,logical[i].access,logical[j].access,m_guest_clears!=nullptr))
    return GpuCodeRefuse("compute.resources.image_alias_layout",
        "request_i,request_j,address_i,size_i,address_j,size_j,format_i,format_j,access_i,access_j",
        {i,j,a.desc.info.data.address,a.desc.info.data.size,b.desc.info.data.address,b.desc.info.data.size,
         uint64_t(a.desc.info.guest_format),uint64_t(b.desc.info.guest_format),uint64_t(logical[i].access),uint64_t(logical[j].access)});
  }
 }
 const auto clean=[&](const auto& alias) {
  if(!m_context.GetBufferCache().GuestComputeClean(alias.address,alias.size,*owner)) return refuse("compute.resources.cache_dirty_pending_or_widened",DirectCpuStatus::CoherenceUnavailable);
  if(!retained_writers.empty() && m_context.RetainedGuestImageId({alias.address,alias.size})) return DirectCpuStatus::Ready;
  return m_context.GetTextureCache().GuestComputeClean(alias.address,alias.size,retry_texture_lock);
 };
 for(size_t l=0;l<owner->Leases().size();++l) for(const auto& alias:owner->Leases()[l].Aliases()) {
  if(owner->Leases()[l].SharesPm4Page()) continue; // Exact snapshots are qualified after queue retirement at scope entry.
  // The probe names this check's refusal; it is passed on unchanged, or replaced by the check after a publication.
  GpuCodeRefusal probe{};
  auto status=[&] { const GpuCodeRefusalScope scope(probe);return clean(alias); }();
  const std::string_view site=probe.site ? probe.site : "";
  // A batch with an exact PM4 read publishes nothing that could reach live PM4, except a dirty image
  // of a page-footprint lease whose publication stays in that lease's pages: images and cached buffers there lie inside them.
  // Qualify refused live PM4 on those pages (virtual and physical); StorageOverlaps refused sharing them with an exact read.
  const uint64_t begin=alias.address-alias.address%TRACKER_PAGE_SIZE,end=Common::AlignUp(alias.address+alias.size,TRACKER_PAGE_SIZE);
  const bool pm4_inside=exact_pm4 && status==DirectCpuStatus::CoherenceUnavailable && site=="compute.scope.texture_dirty" &&
      !admitted[l].ExactFootprint() && m_context.GetTextureCache().NativeYieldContained(alias.address,alias.size,true) &&
      std::ranges::all_of(m_context.GetBufferCache().BufferRanges(begin,end-begin),[&](const GuestRange& range) { return range.address>=begin && range.End()<=end; });
  if(status!=DirectCpuStatus::Ready && probe.site && std::string_view(probe.site)=="compute.scope.texture_dirty") {
   // Names the gate that kept the publication back, and the images left GPU-only in the lease's pages.
   const auto retained=std::atomic_load(&m_context.m_retained_guest_images);
   if(static std::atomic<uint32_t> traced{0};traced.fetch_add(1,std::memory_order_relaxed)<16) {
    std::fprintf(stderr,"GUEST_SCOPE_TEXTURE_DIRTY alias=%llx+%llx exact_pm4=%u exact_footprint=%u pm4_inside=%u retained=%u borrowed=%u\n",
        (unsigned long long)alias.address,(unsigned long long)alias.size,unsigned(exact_pm4),unsigned(admitted[l].ExactFootprint()),unsigned(pm4_inside),
        retained ? unsigned(retained->count) : 0u,unsigned(!borrowed.Empty()));
    m_context.GetTextureCache().TraceScopeDirtyImages(begin,end-begin);
   }
   if(exact_pm4 && !pm4_inside) return GpuCodeRefuse("compute.scope.pm4_batch_texture_dirty",probe.fields,probe.details,nullptr,nullptr,status);
  }
  if(status!=DirectCpuStatus::Ready) return probe.site ? GpuCodeRefuse(probe.site,probe.fields,probe.details,probe.literal,probe.inventory_branch,status) : status;
 }
 owner->SetLogicalRequests(std::move(logical));
 out=std::move(owner);return DirectCpuStatus::Ready;
}

LibKernel::Memory::DirectCpuStatus RenderExecutor::PrepareGuestIndirectComputeResources(const GuestIndirectComputePreparation& group,GuestIndirectComputeResources& out) {
 using namespace LibKernel::Memory;
 const auto refuse=[](const char* site) { return GpuCodeRefuse(site); };
 const auto& cpu=*group.cpu;
 if(!cpu.code || !ComputeCodeSnapshotCurrent(*cpu.code) || cpu.scratch_dwords || cpu.has_address_writes)
  return refuse("compute.indirect_group.program");
 const auto info=cpu.SpecializedResourceInfo();
 if((info.uses_dma && !(info.bvh && GuestDmaProbe() && !m_context.GetGraphics().ray_query_enabled)) ||
    info.uses_gds || info.uses_image_heap || cpu.resources.images.size()!=info.images.size())
  return refuse("compute.indirect_group.resources");
 const GuestResourceStage stage{&info,&cpu.resources};
 std::vector<GuestRange> reads{group.arguments,{cpu.code->guest_address,cpu.code->code.size()*sizeof(uint32_t)}};
 for(const auto& read:cpu.projected_reads) reads.push_back({read.address,read.Bytes().size()});
 std::vector<GuestComputeWrite> outputs;
 const auto retained=std::atomic_load(&m_context.m_retained_guest_images);
 if(retained && retained->count!=2) return refuse("compute.indirect_group.retained_count");
 for(size_t i=0;i<info.images.size();++i) {
  const auto& image=info.images[i];
  const auto descriptor=DecodeNativeDescriptor<ShaderTextureResource>(cpu.resources.images[i]);
  if(descriptor.IsNull()) continue;
  ResolvedTextureDesc resolved;
  if(!ResolveTextureDesc(m_context,image,descriptor,resolved)) return refuse("compute.indirect_group.output");
  const auto& image_info=resolved.desc.info;
  if(retained && m_context.RetainedGuestImageId(image_info.data)) {
   auto view=resolved.desc;
   view.info.metadata={}; // The metadata is checked under the admitted scope before binding.
   if(!image.written || !m_context.GetTextureCache().CanBorrowRetainedGuestImage(view))
    return refuse("compute.indirect_group.output_view");
  }
  if(!image.written) continue;
  if(image.resource_class!=ShaderRecompiler::IR::ImageResourceClass::Storage) return refuse("compute.indirect_group.output");
  outputs.push_back({image_info.data.address,image_info.data.size,true});
  if(image_info.HasMetadata()) {
   if(image_info.metadata.kind!=ImageMetadataKind::Dcc) return refuse("compute.indirect_group.metadata");
   const auto keys=image_info.metadata.range;
   outputs.push_back({keys.address,keys.size,false,true});
  }
 }
 if(std::ranges::count(outputs,true,&GuestComputeWrite::image)!=2)
  return refuse("compute.indirect_group.output_count");
 std::array<std::shared_ptr<const DirectCpuRecord>,2> writers;
 if(retained) for(size_t i=0;i<writers.size();++i) {
  const auto& image=retained->images[i];
  if(std::ranges::find(outputs,GuestComputeWrite{image.range.address,image.range.size,true})==outputs.end())
   return refuse("compute.indirect_group.output_changed");
  writers[i]=image.writer;
 }
 std::vector<GuestComputeWrite> writes;
 const auto status=PrepareGuestResourceBatch(std::span(&stage,1),reads,out.owner,writes,true,false,{},false,
                                            std::span(writers).first(retained ? writers.size() : 0));
 if(status!=DirectCpuStatus::Ready) return status;
 if(!out.owner || std::ranges::any_of(writes,[&](const auto& write) { return std::ranges::find(outputs,write)==outputs.end(); }))
  return refuse("compute.indirect_group.unexpected_write");
 for(const auto& read:reads)
  if(!out.owner->ContainsReadOnlyBacking(read.address,read.size)) return refuse("compute.indirect_group.read_footprint");
 size_t i=0;
 for(const auto& output:outputs) {
  if(!output.image) continue;
  const auto address=out.owner->CanonicalAddress(output.address,output.size);
  if(!address) return refuse("compute.indirect_group.output_backing");
  out.images[i++]={address,output.size};
 }
 if(out.images[0].End()>out.images[1].address && out.images[1].End()>out.images[0].address)
  return refuse("compute.indirect_group.output_alias");
 out.writes=std::move(outputs);
 return DirectCpuStatus::Ready;
}

LibKernel::Memory::DirectCpuStatus RenderExecutor::PrepareGuestComputePairResources(const ComputeCpuSnapshot& producer,const ComputeCpuSnapshot& consumer,uint64_t label64,uint64_t label32,uint64_t writeback,GuestComputePairResources& out) {
 using namespace LibKernel::Memory;
 const auto refuse=[](const char* site) { return GpuCodeRefuse(site); };
 const bool global_writeback=!label32 && !writeback;
 if(!producer.code || !consumer.code || global_writeback==producer.code->SameSource(*consumer.code) ||
    !ComputeCodeSnapshotCurrent(*producer.code) || !ComputeCodeSnapshotCurrent(*consumer.code))
  return refuse("compute.pair.code_identity");
 if(producer.scratch_dwords || consumer.scratch_dwords || producer.has_address_writes || consumer.has_address_writes)
  return refuse("compute.pair.program");
 if(!producer.resources.specialization_reads.empty() && (!global_writeback || producer.projected_reads.empty()))
  return refuse("compute.pair.producer_reads");
 if(!global_writeback && (writeback%256 || label32<writeback || label32-writeback>252)) return refuse("compute.pair.writeback");

 auto first=producer.SpecializedResourceInfo();
 auto second=consumer.SpecializedResourceInfo();
 if(first.uses_dma || second.uses_dma) return refuse("compute.pair.dma");

 const std::array stages{GuestResourceStage{&first,&producer.resources},GuestResourceStage{&second,&consumer.resources}};
 const GuestRange code{producer.code->guest_address,producer.code->code.size()*sizeof(uint32_t)};
 const GuestRange next_code{consumer.code->guest_address,consumer.code->code.size()*sizeof(uint32_t)};
 std::vector<GuestRange> fixed_reads{code};
 if(global_writeback) fixed_reads.push_back(next_code);
 for (const auto& read : producer.projected_reads) fixed_reads.push_back({read.address,read.Bytes().size()});
 for (const auto& read : consumer.projected_reads) fixed_reads.push_back({read.address,read.Bytes().size()});
 GuestComputePairResources pair;
 pair.publish_before_label=global_writeback;
 std::vector<GuestComputeWrite> publications;
 auto status=PrepareGuestResourceBatch(stages,fixed_reads,pair.owner,publications,true);
 if(status!=DirectCpuStatus::Ready) return status;
 // Each local dispatch may write one image and its DCC plane. Their keys must be uncompressed
 // under the live scope before the producer is recorded.
 const bool paired_dcc=!global_writeback && publications.size()==4 &&
                       publications[0].image && publications[1].dcc_keys &&
                       publications[2].image && publications[3].dcc_keys;
 if(paired_dcc) {
  pair.dcc_keys={publications[1],publications[3]};
  publications.erase(publications.begin()+3);
  publications.erase(publications.begin()+1);
 }
 if(publications.empty() || publications.size()>2 ||
    std::ranges::any_of(publications,[](const auto& write) { return !write.image || write.dcc_keys; }))
  return refuse("compute.pair.publications");
 if(!pair.owner || !pair.owner->ContainsReadOnlyBacking(code.address,code.size) ||
    !pair.owner->ContainsReadOnlyBacking(next_code.address,next_code.size))
  return refuse("compute.pair.code_footprint");
 for (const auto* stage : {&producer,&consumer}) for (const auto& read : stage->projected_reads) {
  if (!pair.owner->ContainsReadOnlyBacking(read.address,read.Bytes().size())) return refuse("compute.pair.srt_footprint");
 }
 // The batch appends the producer's writes before the consumer's writes.
 pair.image=publications.front();
 if(publications.size()==2) pair.consumer_write=publications.back();
 const auto writer=pair.owner->CanonicalAddress(pair.image.address,pair.image.size);
 using ShaderRecompiler::IR::ImageResourceClass;
 if(!writer) return refuse("compute.pair.image_link");
 const auto canonical_range=[&](uint64_t address,uint64_t size) {
  return GuestRange{pair.owner->CanonicalAddress(address,size),size};
 };
 const auto overlaps=[](GuestRange a,GuestRange b) {
  return a.address<b.End() && b.address<a.End();
 };
 std::array<GuestRange,2> canonical_keys{};
 if(paired_dcc) {
  for(size_t i=0;i<canonical_keys.size();++i)
   canonical_keys[i]=canonical_range(pair.dcc_keys[i].address,pair.dcc_keys[i].size);
  if(!canonical_keys[0].Valid() || !canonical_keys[1].Valid() || overlaps(canonical_keys[0],canonical_keys[1]))
   return refuse("compute.pair.dcc_overlap");
 }
 bool matched_first_keys=false;
 bool matched_consumer_write=false;
 // An inactive descriptor from the same shader can still carry a static write flag.
 for(size_t index=0;index<second.buffers.size();++index) {
  if(!second.buffers[index].written) continue;
  const auto descriptor=DecodeNativeDescriptor<ShaderBufferResource>(consumer.resources.buffers[index]);
  if(descriptor.Base48() && descriptor.GetSize()) return refuse("compute.pair.consumer_buffer_write");
 }
 for(size_t index=0;index<second.images.size();++index) {
  const auto& image=second.images[index];
  const auto descriptor=DecodeNativeDescriptor<ShaderTextureResource>(consumer.resources.images[index]);
  if(descriptor.IsNull()) continue;
  const bool dcc=!image.r128 && descriptor.MetaCompress();
  if(dcc && !paired_dcc) return refuse("compute.pair.consumer_metadata");
  if(image.written) {
   ResolvedTextureDesc output;
   if(!pair.consumer_write || matched_consumer_write || image.resource_class!=ImageResourceClass::Storage ||
      !ResolveTextureDesc(m_context,image,descriptor,output))
    return refuse("compute.pair.consumer_output");
   const auto output_keys=output.desc.info.metadata.range;
   if(paired_dcc ? canonical_range(output_keys.address,output_keys.size)!=canonical_keys[1] : output.desc.info.HasMetadata())
    return refuse("compute.pair.consumer_output_keys");
   const auto& range=output.desc.info.data;
   const auto actual=pair.owner->CanonicalAddress(range.address,range.size);
   const auto expected=pair.owner->CanonicalAddress(pair.consumer_write->address,pair.consumer_write->size);
   if(!actual || actual!=expected || range.size!=pair.consumer_write->size ||
      (writer<actual+range.size && actual<writer+pair.image.size))
    return refuse("compute.pair.consumer_output_range");
   matched_consumer_write=true;
   continue;
  }
  if(image.resource_class==ImageResourceClass::Storage) return refuse("compute.pair.consumer_storage");
  if(!image.read) continue;
  ResolvedTextureDesc info;
  if(!ResolveTextureDesc(m_context,image,descriptor,info)) {
   if(dcc) return refuse("compute.pair.consumer_metadata");
   continue;
  }
  auto& desc=info.desc.info;
  const bool linked=desc.data.size==pair.image.size && pair.owner->CanonicalAddress(desc.data.address,desc.data.size)==writer;
  if(dcc) {
   const auto keys=canonical_range(desc.metadata.range.address,desc.metadata.range.size);
   if(!linked) {
    if(!keys.Valid() || overlaps(keys,canonical_keys[0]) || overlaps(keys,canonical_keys[1]))
     return refuse("compute.pair.auxiliary_dcc_overlap");
    continue;
   }
   if(keys!=canonical_keys[0]) return refuse("compute.pair.consumer_metadata");
   matched_first_keys=true;
   desc.metadata={};
  }
  if(!linked || desc.HasMetadata()) continue;
  desc.data.address=writer;
  pair.consumer_image=desc;
 }
 if(pair.consumer_image.data.Empty() || (paired_dcc && !matched_first_keys)) return refuse("compute.pair.image_link");
 if(bool(pair.consumer_write)!=matched_consumer_write) return refuse("compute.pair.unmatched_publication");

 // The aligned writeback block fits in the label32 page. The 64-bit label can share a GPU read page.
 status=pair.owner->AcquireDisjointPm4Label64(label64,DirectCpuAccess::Write64,pair.label64_write);
 if(status!=DirectCpuStatus::Ready) return GpuCodeRefuse("compute.pair.label64_write","address",{label64},nullptr,nullptr,status);
 if(!global_writeback) {
  status=pair.owner->AcquireDisjointPm4Label64(label64,DirectCpuAccess::Read64,pair.labels[0]);
  if(status!=DirectCpuStatus::Ready) return GpuCodeRefuse("compute.pair.label64_read","address",{label64},nullptr,nullptr,status);
  status=AcquireDirectCpu(label32,DirectCpuAccess::Read32,pair.labels[1]);
  if(status!=DirectCpuStatus::Ready) return GpuCodeRefuse("compute.pair.label32","address",{label32},nullptr,nullptr,status);
 }
 out=std::move(pair);
 return DirectCpuStatus::Ready;
}

static vk::Sampler NativeSampler(RenderContext& context, const ShaderRecompiler::IR::CompiledShaderInfo& program, uint32_t index, const ShaderRecompiler::IR::DescriptorValue& value) {
	auto        descriptor = DecodeNativeDescriptor<ShaderSamplerResource>(value);
	const auto& sampler = program.info.samplers[index];
	if (!sampler.depth_compare) {
		descriptor.fields[0] &= ~(0x7u << 12u);
	}
	if (sampler.force_point_filtering) {
		descriptor.SetPointFiltering();
	}
	// The console never wraps within a cube face unless told to: repeating would blend in the
	// opposite edge. shortcut: clamping does not blend in the neighbouring face either; bind native
	// cube views when a title shows face seams.
	if (sampler.cube_faces && !descriptor.DisableCubeWrap()) {
		constexpr auto Clamp = static_cast<uint32_t>(Prospero::SamplerClampMode::kClampLastTexel);
		descriptor.fields[0] = (descriptor.fields[0] & ~0x3fu) | Clamp | (Clamp << 3u);
	}
	return context.GetSamplerCache().GetSampler(descriptor, sampler.integer_border);
}

static vk::DescriptorBufferInfo NativeUpload(RenderContext&            context,
                                             std::span<const uint32_t> data) {
	EXIT_IF(data.empty());
	EXIT_IF(context.GetCommandScheduler().Current().IsInvalid());
	auto&      buffer = context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
	const auto offset = buffer.Copy(data.data(), data.size_bytes(), 256);
	return {buffer.Handle(), offset, data.size_bytes()};
}

void RenderExecutor::BindImage(ImageId id, bool storage) {
	if (!id) {
		return;
	}
	auto& image = m_context.GetTextureCache().GetImage(id);
	if (image.binding.is_bound) {
		image.binding.force_general |= image.binding.shader_write != storage;
	}
	image.binding.is_bound = true;
	image.binding.shader_write |= storage;
	image.usage.storage |= storage;
	m_bound_images.push_back(id);
}

void RenderExecutor::BindRenderTarget(ImageId id) {
	auto& image             = m_context.GetTextureCache().GetImage(id);
	image.binding.is_target = true;
	m_bound_images.push_back(id);
}

void RenderExecutor::ResetBindings() {
	for (const auto id: m_bound_images) {
		m_context.GetTextureCache().m_slot_images[id].binding = {};
	}
	m_bound_images.clear();
}

void RenderExecutor::PrepareBindings(const ShaderStageRuntime& runtime,
                                     PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer bind_timer(PerfStats::Counter::BindPrepareNs, PerfStats::BindProfEnabled());
	EXIT_IF(!runtime);
	const auto& program  = *runtime.program;
	const auto& snapshot = *runtime.resources;
	prepared.runtime = &runtime;
	prepared.gds = {nullptr, 0, VK_WHOLE_SIZE};
	prepared.flattened_srt = {};
	prepared.shader_data_buffer = {};
	prepared.buffer_sources.clear();
	prepared.buffers.clear();
	prepared.shared_memory = {};
	prepared.images.resize(program.info.images.size());
	prepared.samplers.clear();
	prepared.shader_data.clear();
	const uint32_t inplace = ResolveInplaceMode() == 0 || TextureDescMemoMode() != 1 ||
	                                 (ResolveInplaceMode() == 1 && PerfStats::AbOff("resolve_inplace"))
	                             ? 0u
	                             : ResolveInplaceMode();
	const uint32_t slot_mode = TextureSlotMemoMode() == 0 || inplace == 0 || TextureCache::FindImageMemoMode() != 1 ||
	                                   (TextureSlotMemoMode() == 1 && PerfStats::AbOff("texture_slot_memo"))
	                               ? 0u
	                               : TextureSlotMemoMode();
	// Off: forget the slots, images[] no longer follows them. New ones keep nothing.
	prepared.image_memo.resize(slot_mode != 0 ? prepared.images.size() : 0u);
	uint32_t kept         = 0;
	uint32_t kept_slots   = 0;
	uint32_t kept_batched = 0;
	std::array<uint32_t, PrepassTextures> memo_slots;
	const bool prepass = TexturePrepassEnabled() && inplace != 0 && program.info.images.size() > 1 &&
	                     program.info.images.size() <= PrepassTextures && Common::GuestMemory::base == 0 &&
	                     TextureCache::FindImageMemoMode() == 1 && !PerfStats::AbOff("texture_prepass");
	uint64_t replayed = prepass ? ReplayStageTextures(m_context.GetTextureCache(), program.info.images, snapshot.images,
	                                                  prepared.image_memo, memo_slots)
	                            : 0;
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		if (program.info.images[i].heap) {
			prepared.images[i] = {};
			if (slot_mode != 0) {
				prepared.image_memo[i] = {};
			}
			continue;
		}
		// A sampled texture whose descriptor enables mip statistics counts in its counter, which
		// texture streamers read back (MipStats::Report).
		if (MipStats::Enabled() && !program.info.images[i].written &&
		    snapshot.images[i].dword_count >= 8) {
			const auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]);
			if (descriptor.MipStatsCntEn()) {
				MipStats::Mark(descriptor.MipStatsCntId(), descriptor.Base40(), descriptor.BaseLevel(), descriptor.MinLod());
			}
		}
		if (inplace != 0) {
			auto&          out   = prepared.images[i];
			const uint64_t epoch =
			    inplace == 2 || slot_mode == 2 ? m_context.GetTextureCache().ImageIndexEpoch() : 0;
			const bool batched = ((replayed >> (i % PrepassTextures)) & 1u) != 0;
			if (!batched && replayed != 0 &&
			    !DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]).IsNull()) {
				replayed = 0; // this texture's own search may replace the images of the next ones (a null T# has none)
			}
			auto* const slot      = slot_mode != 0 ? &prepared.image_memo[i] : nullptr;
			const bool  same_slot = slot != nullptr && slot->resource == &program.info.images[i] &&
			                       slot->value == snapshot.images[i] &&
			                       (batched || m_context.GetTextureCache().ReplayKeptTexture(slot->id, slot->epoch));
			if (same_slot) {
				// `out` is as ResolveKeptTexture left it, plus the view and layout of that draw.
				NoteLodStats(DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]));
				out.image_view = nullptr;
				out.layout     = vk::ImageLayout::eUndefined;
				out.mip_views.clear();
				kept_slots++;
			} else if (slot != nullptr) {
				*slot = {};
			}
			if (same_slot || ResolveKeptTexture(program.info.images[i], snapshot.images[i], out, inplace == 2, slot,
			                                    prepass ? memo_slots[i] : NoMemoSlot, batched)) {
				kept++;
				kept_batched += batched ? 1u : 0u;
				if (inplace == 2 || (slot_mode == 2 && same_slot)) {
					const auto check = ResolveTexture(program.info.images[i], snapshot.images[i]);
					const bool same_rest = check.image_view == out.image_view && check.layout == out.layout &&
					                       check.mip_views.empty() && check.first_sample == out.first_sample &&
					                       SameImageDescExact(check.desc, out.desc);
					PerfStats::Add(PerfStats::Counter::RiChecked, 1);
					if (!same_rest || check.image_id != out.image_id) {
						const bool raced = same_rest &&
						                   m_context.GetTextureCache().ImageIndexEpoch() != epoch;
						PerfStats::Add(raced ? PerfStats::Counter::RiRaced : PerfStats::Counter::RiDiffs, 1);
						static std::atomic<uint32_t> logged {0};
						if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
							std::printf("%s=2: %s addr=0x%016" PRIx64 " image %u/%u desc %s\n",
							            same_slot ? "KYTY_TEXTURE_SLOT_MEMO" : "KYTY_RESOLVE_INPLACE",
							            raced ? "raced" : "diff", out.desc.info.data.address,
							            out.image_id.index, check.image_id.index, same_rest ? "same" : "differs");
						}
					}
				}
				BindImage(out.image_id, out.desc.type == TextureCache::BindingType::Storage);
				continue;
			}
			if (batched) {
				replayed = 0; // its memo entry was taken since: it is searched after all
			}
		}
		t_binding_shader_hash = program.shader_hash;
		auto binding = ResolveTexture(program.info.images[i], snapshot.images[i]);
		t_binding_shader_hash = 0;
		BindImage(binding.image_id, binding.desc.type == TextureCache::BindingType::Storage);
		binding.mip_views.swap(prepared.images[i].mip_views);
		binding.mip_views.clear();
		prepared.images[i] = std::move(binding);
		if (inplace != 0) {
			MarkStableTexture(program.info.images[i], snapshot.images[i]);
		}
	}
	if (kept != 0) {
		// Batched: no atomic per binding in the arm being timed.
		thread_local uint64_t pending       = 0;
		thread_local uint64_t pending_slots = 0;
		thread_local uint64_t pending_batch = 0;
		pending_slots += kept_slots;
		pending_batch += kept_batched;
		if ((pending += kept) >= 4096) {
			PerfStats::Add(PerfStats::Counter::RiKept, pending);
			PerfStats::Add(PerfStats::Counter::RiSlots, pending_slots);
			PerfStats::Add(PerfStats::Counter::RiBatched, pending_batch);
			pending       = 0;
			pending_slots = 0;
			pending_batch = 0;
		}
	}
	prepared.samplers.reserve(program.info.samplers.size());
	PerfStats::ScopedTimer sampler_timer(PerfStats::Counter::BindSamplerNs,
	                                     PerfStats::SrtProfEnabled() && !program.info.samplers.empty());
	for (uint32_t i = 0; i < program.info.samplers.size(); i++) {
		prepared.samplers.push_back(NativeSampler(
		    m_context, program, i, snapshot.samplers[program.info.samplers[i].snapshot_index]));
	}
	prepared.shader_data.reserve(program.bindings.ShaderDataDwords());
	for (const auto reg: program.info.user_data_registers) {
		prepared.shader_data.push_back(snapshot.user_data[reg - program.user_data_base]);
	}
	prepared.shader_data.resize(program.bindings.ShaderDataDwords());
	if (program.bindings.descriptor_counts[static_cast<size_t>(BindingKind::Gds)] != 0) {
		prepared.gds.buffer = m_context.GetBufferCache().GetGdsBuffer()->Handle();
	}
}

namespace {

using StatsClock = std::chrono::steady_clock;

uint64_t StatsNs(StatsClock::time_point a, StatsClock::time_point b) {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}

// KYTY_BIND_MEMO_STATS: one FindBuffers slot, timed from construction; at destruction it counts
// whether the slot found the same source for the same program and V# as its previous draw.
struct FindSlotStats {
	FindSlotStats(PreparedBindings::BufferSlotStats* slot, const PreparedBindings::BufferSource& source,
	              const void* program, const ShaderRecompiler::IR::DescriptorValue& value, bool written,
	              const BufferCache& cache)
	    : slot(slot), source(source), program(program), value(value), written(written), cache(cache) {
		if (slot != nullptr) {
			const auto c0 = StatsClock::now();
			start         = StatsClock::now();
			PerfStats::Add(PerfStats::Counter::FbClockNs, StatsNs(c0, start));
			epoch = cache.BufferSetEpoch();
		}
	}
	~FindSlotStats() {
		if (slot == nullptr) return;
		const auto ns = StatsNs(start, StatsClock::now());
		PerfStats::Add(PerfStats::Counter::FbSlots, 1);
		PerfStats::Add(PerfStats::Counter::FbNs, ns);
		// Sentinel write ranges also depend on the other stages (not kept, as in the fork).
		const bool sentinel = written && DecodeNativeDescriptor<ShaderBufferResource>(value).NumRecords() == UINT32_MAX;
		if (!sentinel && slot->program == program && slot->value == value && slot->find_epoch == epoch &&
		    epoch == cache.BufferSetEpoch() && slot->source.address == source.address &&
		    slot->source.size == source.size && slot->source.id == source.id) {
			PerfStats::Add(PerfStats::Counter::FbHit, 1);
			PerfStats::Add(PerfStats::Counter::FbHitNs, ns);
		}
		slot->program    = sentinel ? nullptr : program;
		slot->value      = value;
		slot->source     = source;
		slot->find_epoch = cache.BufferSetEpoch();
	}
	PreparedBindings::BufferSlotStats*           slot;
	const PreparedBindings::BufferSource&        source;
	const void*                                  program;
	const ShaderRecompiler::IR::DescriptorValue& value;
	bool                                         written;
	const BufferCache&                           cache;
	StatsClock::time_point                       start {};
	uint64_t                                     epoch = 0;
};

// KYTY_BIND_MEMO_STATS: classifies one NativeStorageBuffer call of RebindBuffers (CP back thread).
void NoteBindStats(BufferCache& cache, PreparedBindings::BufferSlotStats& slot,
                   const PreparedBindings::BufferSource& source, const ShaderRecompiler::IR::BufferResource& resource,
                   const vk::DescriptorBufferInfo& info, uint32_t offset, uint64_t epoch0, uint64_t uploads0,
                   uint64_t other0, uint64_t clock_ns, uint64_t ns) {
	using PerfStats::Add;
	using C = PerfStats::Counter;
	Add(C::BmCalls, 1);
	Add(C::BmNs, ns);
	Add(C::BmClockNs, clock_ns);
	const bool texel = resource.formatted || (resource.read && Config::SyncRawImageBuffersEnabled());
	const auto kind  = static_cast<uint32_t>(resource.written ? 1 : texel ? 3 : 2);
	const bool upload = cache.SyncUploads() != uploads0;
	const bool other  = cache.SyncOther() != other0;
	const bool stream = info.buffer && info.buffer == cache.GetUtilityBuffer(MemoryUsage::Stream).Handle();
	bool       kept   = false;
	if (source.address == 0 || source.size == 0) {
		Add(C::BmNull, 1);
		Add(C::BmNullNs, ns);
	} else if (resource.written) {
		Add(C::BmWritten, 1);
		Add(C::BmWrittenNs, ns);
	} else if (stream) {
		Add(C::BmStream, 1);
		Add(C::BmStreamNs, ns);
	} else if (upload || other) {
		Add(C::BmWork, 1);
		Add(C::BmWorkNs, ns);
		kept = !other; // after an upload the range is clean: a memo may store it
	} else {
		kept = true;
		Add(C::BmClean, 1);
		Add(C::BmCleanNs, ns);
		if (kind == 3) {
			Add(C::BmTexel, 1);
			Add(C::BmTexelNs, ns);
		}
		const bool same_key = slot.kept && slot.address == source.address && slot.size == source.size &&
		                      slot.kind == kind && slot.bind_epoch == epoch0 && epoch0 == cache.BufferSetEpoch();
		if (same_key && slot.info == info && slot.offset == offset) {
			Add(C::BmSlotHit, 1);
			Add(C::BmSlotHitNs, ns);
			if (kind == 3) {
				Add(C::BmSlotTexel, 1);
				Add(C::BmSlotTexelNs, ns);
			}
		} else if (same_key) {
			Add(C::BmSlotDiff, 1);
		}
		struct RangeEntry {
			uint64_t                 address = 0, size = 0, epoch = UINT64_MAX;
			vk::DescriptorBufferInfo info;
			uint32_t                 offset = 0, kind = 0;
		};
		static std::array<RangeEntry, 4096> table {}; // back thread only
		auto& e = table[((source.address ^ (source.size << 40u) ^ kind) * 0x9e3779b97f4a7c15ull) >> 52u];
		if (e.address == source.address && e.size == source.size && e.kind == kind && e.epoch == epoch0 &&
		    epoch0 == cache.BufferSetEpoch() && e.info == info && e.offset == offset) {
			Add(C::BmRangeHit, 1);
			Add(C::BmRangeHitNs, ns);
		}
		e = {source.address, source.size, cache.BufferSetEpoch(), info, offset, kind};
	}
	slot = {slot.program, slot.value, slot.source, slot.find_epoch, source.address, source.size,
	        cache.BufferSetEpoch(), info, offset, kind, kept};
}

// KYTY_BIND_MEMO (default 1): buffer slot memo, after pengui07/KytyPS5 (Petr, GPL-2.0).
//   0: off: every slot looks its buffer up (FindBuffers) and binds it (RebindBuffers) at each draw;
//   1 (default): a slot keeps its source while its V# and slot metadata, the buffer set and the guest virtual
//      ranges are unchanged, and keeps its plain-read binding while its range, the buffer set and the
//      CPU-dirty epochs of the 64 KiB blocks it covers are unchanged; in-session A/B:
//      KYTY_AB_FLAG=bind_memo (arm 0 = off). Entries left during an off arm stay exact: every input
//      they depend on is in their key;
//   2: verify: each slot a memo would keep is looked up and bound anyway and compared ("PERF bindverify").
// Off while imported memory, the late-read detector or a GPU capture is active (their bookkeeping
// runs inside the lookups).
int BindMemoMode(const BufferCache& cache) {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_BIND_MEMO");
		const int   m     = value == nullptr ? 1 : std::atoi(value);
		if (value != nullptr) {
			std::printf("KYTY_BIND_MEMO=%d\n", m);
		}
		return m;
	}();
	if (mode == 0 || cache.ImportActive() || LateRead::Enabled() || GpuCapture::Enabled()) [[unlikely]] {
		return 0;
	}
	return mode == 1 && PerfStats::AbOff("bind_memo") ? 0 : mode;
}

// KYTY_BIND_MEMO=2: the first differences, in the log (counts: "PERF bindverify", KYTY_PERF_STATS=1).
void NoteVerifyDiff(const char* what, uint64_t address, uint64_t size, const char* why) {
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
		std::printf("KYTY_BIND_MEMO=2: %s diff addr=0x%016" PRIx64 " size=0x%" PRIx64 ": %s\n", what, address, size, why);
	}
}

// KYTY_BIND_MEMO: one FindBuffers slot. Reads the generations before the lookup (an edit during it
// makes the next draw miss) and stores the found source at destruction; in verify mode compares it
// with the kept one.
struct FindSlotMemo {
	FindSlotMemo(PreparedBindings::BufferSlotMemo* memo, const PreparedBindings::BufferSource& source,
	             const ShaderRecompiler::IR::DescriptorValue& value, const ShaderRecompiler::IR::BufferResource& metadata,
	             const BufferCache& cache, bool check)
	    : memo(memo), source(source), value(value), metadata(metadata), check(check) {
		if (memo != nullptr) {
			buffers = cache.BufferSetEpoch();
			ranges  = LibKernel::Memory::VirtualRangesGeneration();
			kept    = memo->source;
		}
	}
	~FindSlotMemo() {
		if (memo == nullptr) return;
		if (check) {
			PerfStats::Add(PerfStats::Counter::BvFindChecked, 1);
			if (source.address != kept.address || source.size != kept.size || source.id != kept.id) {
				PerfStats::Add(PerfStats::Counter::BvFindDiffs, 1);
				NoteVerifyDiff("find", source.address, source.size, "other source");
			}
		}
		// Sentinel write ranges also depend on the other stages' reads: not kept.
		const bool sentinel =
		    metadata.written && DecodeNativeDescriptor<ShaderBufferResource>(value).NumRecords() == UINT32_MAX;
		memo->value           = value;
		memo->max_byte_extent = metadata.max_byte_extent;
		memo->written         = metadata.written;
		memo->scalar          = metadata.scalar;
		memo->find_kept       = !sentinel;
		memo->find_buffers    = buffers;
		memo->find_ranges     = ranges;
		memo->source          = source;
	}
	PreparedBindings::BufferSlotMemo*            memo;
	const PreparedBindings::BufferSource&        source;
	const ShaderRecompiler::IR::DescriptorValue& value;
	const ShaderRecompiler::IR::BufferResource&  metadata;
	bool                                         check;
	PreparedBindings::BufferSource               kept;
	uint64_t                                     buffers = 0, ranges = 0;
};

bool FindKept(const PreparedBindings::BufferSlotMemo& memo, const ShaderRecompiler::IR::DescriptorValue& value,
              const ShaderRecompiler::IR::BufferResource& metadata, const BufferCache& cache) {
	return memo.find_kept && memo.value == value && memo.max_byte_extent == metadata.max_byte_extent &&
	       memo.written == metadata.written && memo.scalar == metadata.scalar &&
	       memo.find_buffers == cache.BufferSetEpoch() &&
	       memo.find_ranges == LibKernel::Memory::VirtualRangesGeneration();
}

} // namespace

void RenderExecutor::FindBuffers(std::span<PreparedBindings* const> stages) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer bind_timer(PerfStats::Counter::BindFindBuffersNs, PerfStats::BindProfEnabled());
	auto& cache = m_context.GetBufferCache();
	const bool memo_stats = PerfStats::BindMemoStatsEnabled();
	const auto owner=m_context.GuestComputeOwner();
	const int memo_mode = owner && std::ranges::any_of(owner->Requests(), &LibKernel::Memory::DirectGpuResourceRequest::pm4_exact_read) ? 0 : BindMemoMode(cache);
	BufferCache::UploadBatch upload_batch(cache);
	for (auto* stage: stages) {
		auto& prepared = *stage;
		const auto& program  = *prepared.runtime->program;
		const auto& snapshot = *prepared.runtime->resources;
		const auto& layout   = program.bindings;
		prepared.buffer_sources.resize(layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)]);
		if (layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)] == 0) {
			continue;
		}
		if (memo_stats) {
			prepared.buffer_stats.resize(prepared.buffer_sources.size());
		}
		if (memo_mode != 0) {
			prepared.buffer_memo.resize(prepared.buffer_sources.size());
		}
		for (uint32_t resource = 0; resource < program.info.buffers.size(); ++resource) {
			const auto& metadata = program.info.buffers[resource];
			if (metadata.descriptor_index == UINT32_MAX) continue;
			auto& source = prepared.buffer_sources[metadata.descriptor_index];
			PreparedBindings::BufferSlotMemo* memo  = nullptr;
			bool                              check = false;
			if (memo_mode != 0) {
				memo = &prepared.buffer_memo[metadata.descriptor_index];
				if (FindKept(*memo, snapshot.buffers[resource], metadata, cache)) {
					if (memo_mode == 1) {
						source = memo->source;
						continue;
					}
					check = true;
				}
			}
			const FindSlotMemo slot_memo(memo, source, snapshot.buffers[resource], metadata, cache, check);
			const FindSlotStats slot_stats(memo_stats ? &prepared.buffer_stats[metadata.descriptor_index] : nullptr,
			                               source, &program, snapshot.buffers[resource], metadata.written, cache);
			const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(snapshot.buffers[resource]);
			const auto address = descriptor.Base48();
			auto size = BufferBindingSize(metadata, descriptor);
			if (address < BufferCache::CACHING_PAGESIZE || size == 0) {
				source = {};
				continue;
			}
			if (descriptor.NumRecords() == UINT32_MAX) {
				if (program.info.buffers[resource].written) {
					// Sentinel write ranges end before tables captured by any bound stage. A
					// compute dispatch's own scalar reads may overlap its writes (the scalar cache
					// is not coherent with the dispatch's vector writes, so the values captured at
					// dispatch start are a valid result), so a table at the start of its own range
					// is allowed; later tables still end the range so it never grows past the
					// existing limits. A V# whose address words come from host buffer loads gets no
					// such exception: the dispatch's vector loads see its own writes. A V# bound at the
					// base of its address (user_base) is not ended by them: a table between the base
					// and the address would cut the stores off.
					for (const auto* reader: stages) {
						const bool own_compute_reads = reader == stage && program.stage == ShaderType::Compute &&
						                               !metadata.host_load_words;
						for (const auto [read_address, read_size]: reader->runtime->resources->specialization_reads) {
							if (read_size == 0) continue;
							if (metadata.user_base && own_compute_reads) continue;
							if (read_address > address) {
								size = std::min(size, read_address - address);
							} else if (address - read_address < read_size && !own_compute_reads) {
								EXIT("scalar resource reads overlap a shader buffer write\n");
							}
						}
					}
				}
				//  PPSA15246
				const auto& graphics = m_context.GetGraphics();
				const auto  limit =
				    uint64_t {graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange} -
				    (graphics.StorageMinAlignment() - 1);
				size = std::min({size, uint64_t {256} * 1024 * 1024, limit});
			}
			// Finite GPU descriptors can span sparse PRT holes (reserved ranges are known); clamp
			// only oversized/sentinel ranges. Guest shaders often leave descriptors that a runtime
			// branch never uses filled with stale data; hardware only faults on access, so a range
			// outside every guest mapping binds nothing (reads return zero, writes are dropped)
			// instead of aborting.
			bool unmapped = size != 0 && !Libs::LibKernel::Memory::IsVirtualAddressKnown(address);
			if (!unmapped && (size >= (uint64_t {1} << 30u) || descriptor.NumRecords() == UINT32_MAX)) {
				// Oversized finite pool windows are mapped in pieces, so they end at their last
				// committed range; sentinel ranges stop at the first hole.
				const auto mapped_size = Libs::LibKernel::Memory::TryClampRangeSize(
				    address, size, descriptor.NumRecords() != UINT32_MAX);
				unmapped               = mapped_size == 0;
				size                   = mapped_size;
				// A window over 4 GiB or more of adjacent mappings still exceeds one storage view.
				// shortcut: accesses past the device limit read zero and drop writes; route such
				// buffers through BDA addressing (upstream KytyPS5 #978) if a title needs them.
				const auto& graphics = m_context.GetGraphics();
				size = std::min(size,
				                uint64_t {graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange} -
				                    (graphics.StorageMinAlignment() - 1));
				// The host buffer must also stay within the device buffer limit (2 GiB on AMD).
				size = cache.FitWindow(address, size);
			}
			if (unmapped) {
				// The first 32, then one line at each power of two.
				static std::atomic<uint32_t> ignored {0};
				if (const auto n = ignored.fetch_add(1, std::memory_order_relaxed) + 1;
				    n <= 32 || std::has_single_bit(n)) {
					LOGF("FindBuffers: unmapped buffer descriptor ignored: shader=0x%016" PRIx64
					     " buffer=%u addr=0x%016" PRIx64 " size=0x%016" PRIx64 " (%u so far)\n",
					     program.shader_hash, resource, address, size, n);
				}
				source = {};
				continue;
			}
			// A buffer that starts in guest memory can still end past the guest address range.
			if (const auto available = GuestRange::Available(address); size > available) {
				static std::atomic<uint32_t> cut {0};
				if (const auto n = cut.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
					LOGF("FindBuffers: buffer descriptor cut at the end of guest memory: shader=0x%016" PRIx64
					     " buffer=%u addr=0x%016" PRIx64 " size=0x%016" PRIx64 " (%u so far)\n",
					     program.shader_hash, resource, address, size, n);
				}
				size = available;
			}
			auto selected=address;
			bool staged=false;
			if (owner) {
				staged=owner->StagesPm4Read(address,size) || owner->StagesDrawPm4Buffer(address,size);
				if (!staged) selected=owner->CanonicalAddress(address,size);
				if (!selected) throw std::runtime_error("GUEST_COMPUTE_REFUSED buffer_not_admitted");
			}
			source = {selected, size, staged ? NULL_BUFFER_ID : cache.FindBuffer(selected, size)};
		}
	}
}

void RenderExecutor::RebindBuffers(PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer bind_timer(PerfStats::Counter::BindBuffersNs, PerfStats::BindProfEnabled());
	const auto& program   = *prepared.runtime->program;
	const auto& snapshot  = *prepared.runtime->resources;
	const auto& layout    = program.bindings;
	// A biased compute scope retires before the next dispatch can reuse its host snapshots.
	// Separate storage survives submissions triggered by the regular upload rings during binding.
	auto* const guest_snapshots = program.stage == ShaderType::Compute && !program.info.uses_dma ? &m_guest_compute_snapshots : nullptr;
	uint64_t guest_snapshot_end = 0;

	prepared.buffers.resize(layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)]);
	std::fill(prepared.shader_data.begin() + layout.memory_offset_dword,
	          prepared.shader_data.end(), 0);
	auto pack_memory_offset = [&](uint32_t index, uint32_t offset) {
		const auto dword = layout.memory_offset_dword + index / 4u;
		const auto shift = (index % 4u) * 8u;
		prepared.shader_data[dword] |= offset << shift;
	};
	const bool memo_stats = PerfStats::BindMemoStatsEnabled();
	if (memo_stats) {
		prepared.buffer_stats.resize(prepared.buffers.size());
	}
	auto&     cache     = m_context.GetBufferCache();
	const auto owner=m_context.GuestComputeOwner();
	const int memo_mode = owner && std::ranges::any_of(owner->Requests(), &LibKernel::Memory::DirectGpuResourceRequest::pm4_exact_read) ? 0 : BindMemoMode(cache);
	if (memo_mode != 0) {
		prepared.buffer_memo.resize(prepared.buffers.size());
	}
	for (const auto& resource: program.info.buffers) {
		const auto index = resource.descriptor_index;
		if (index == UINT32_MAX) continue;
		uint32_t buffer_offset = 0;
		PerfStats::ScopedTimer obtain_timer(PerfStats::Counter::BindObtainNs, PerfStats::SrtProfEnabled());
		const auto& source = prepared.buffer_sources[index];
		// Plain reads only: written bindings record GPU ownership and texel reads may copy an image.
		const bool plain_read = !resource.written && !resource.formatted &&
		                        !(resource.read && Config::SyncRawImageBuffersEnabled());
		if (memo_mode != 0 && plain_read && source.address != 0 && source.size != 0) {
			auto&      memo      = prepared.buffer_memo[index];
			const auto cpu_epoch = cache.CpuDirtyEpoch(source.address, source.size); // before the dirty check
			const bool kept = memo.bind_kept && memo.address == source.address && memo.size == source.size &&
			                  memo.bind_subword == resource.subword &&
			                  memo.bind_buffers == cache.BufferSetEpoch() && memo.cpu_epoch == cpu_epoch;
			if (kept && memo_mode == 1) {
				// The range is as clean as when it was bound: the lookup would find the same buffer
				// and have nothing to upload.
				GpuCapture::Touch(source.address, source.size);
				cache.TouchBinding(*memo.buffer, source.address, source.size);
				prepared.buffers[index] = memo.info;
				buffer_offset           = memo.offset;
			} else {
				const auto    uploads0 = cache.SyncUploads();
				const auto    other0   = cache.SyncOther();
				const Buffer* buffer   = nullptr;
				prepared.buffers[index] = NativeStorageBuffer(m_context, source, resource, buffer_offset, guest_snapshots, guest_snapshot_end, &buffer);
				const auto& info   = prepared.buffers[index];
				const bool  stream = info.buffer == cache.GetUtilityBuffer(MemoryUsage::Stream).Handle();
				const bool  other  = cache.SyncOther() != other0;
				if (kept) {
					PerfStats::Add(PerfStats::Counter::BvBindChecked, 1);
					const char* why = stream                            ? "stream copy"
					                  : other                           ? "image or imported sync"
					                  : cache.SyncUploads() != uploads0 ? "upload"
					                  : info != memo.info               ? "other descriptor"
					                  : buffer_offset != memo.offset    ? "other offset"
					                                                    : nullptr;
					if (why != nullptr && cache.CpuDirtyEpoch(source.address, source.size) != cpu_epoch) {
						// A guest write that faulted during this lookup: had it landed just after,
						// the full path would miss it too until the next draw.
						PerfStats::Add(PerfStats::Counter::BvBindRaced, 1);
					} else if (why != nullptr) {
						PerfStats::Add(PerfStats::Counter::BvBindDiffs, 1);
						NoteVerifyDiff("bind", source.address, source.size, why);
					}
				} else if (memo_mode == 2) {
					PerfStats::Add(PerfStats::Counter::BvBindMisses, 1);
				}
				// A stream copy is valid for this draw only; image copies are redone at each bind.
				memo.bind_kept    = !stream && !other && buffer != nullptr;
				memo.bind_subword = resource.subword;
				memo.address      = source.address;
				memo.size         = source.size;
				memo.bind_buffers = cache.BufferSetEpoch();
				memo.cpu_epoch    = cpu_epoch;
				memo.buffer       = buffer;
				memo.info         = info;
				memo.offset       = buffer_offset;
			}
		} else if (memo_stats) [[unlikely]] {
			const auto c0      = StatsClock::now();
			const auto c1      = StatsClock::now();
			const auto epoch0  = cache.BufferSetEpoch();
			const auto upload0 = cache.SyncUploads();
			const auto other0  = cache.SyncOther();
			prepared.buffers[index] = NativeStorageBuffer(m_context, prepared.buffer_sources[index],
			                                              resource, buffer_offset, guest_snapshots, guest_snapshot_end);
			NoteBindStats(cache, prepared.buffer_stats[index], prepared.buffer_sources[index], resource,
			              prepared.buffers[index], buffer_offset, epoch0, upload0, other0, StatsNs(c0, c1),
			              StatsNs(c1, StatsClock::now()));
		} else {
			prepared.buffers[index] = NativeStorageBuffer(m_context, prepared.buffer_sources[index],
			                                              resource, buffer_offset, guest_snapshots, guest_snapshot_end);
		}
		pack_memory_offset(index, buffer_offset);
		// Null bindings allow 0 bytes, not the shared null buffer's 16, so no store reaches it.
		prepared.shader_data[layout.MemorySizeDword() + index] =
		    static_cast<uint32_t>(prepared.buffer_sources[index].size + buffer_offset);
	}
	PerfStats::ScopedTimer upload_timer(PerfStats::Counter::BindUploadNs, PerfStats::SrtProfEnabled());
	if (layout.descriptor_counts[static_cast<size_t>(BindingKind::FlattenedSrt)] != 0) {
		prepared.flattened_srt = NativeUpload(m_context, snapshot.flattened_srt);
	}
	if (layout.descriptor_counts[static_cast<size_t>(BindingKind::ShaderData)] != 0) {
		prepared.shader_data_buffer = NativeUpload(m_context, prepared.shader_data);
	}
}

void RenderExecutor::RebindImages(PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	PerfStats::ScopedTimer bind_timer(PerfStats::Counter::BindImagesNs, PerfStats::BindProfEnabled());
	const auto& program  = *prepared.runtime->program;
	const auto& snapshot = *prepared.runtime->resources;
	auto&       images   = prepared.images;
	auto& texture_cache = m_context.GetTextureCache();
	// Acquire each view before a later overlapping descriptor can replace its image.
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		if (!images[i].image_id) continue;
		auto& old_image = texture_cache.m_slot_images[images[i].image_id];
		auto* slot      = i < prepared.image_memo.size() && prepared.image_memo[i].resource != nullptr
		                      ? &prepared.image_memo[i]
		                      : nullptr;
		if (!old_image.registered || old_image.binding.needs_rebind) {
			old_image.binding = {};
			if (slot != nullptr) {
				*slot = {};
				slot  = nullptr;
			}
			images[i] = ResolveTexture(program.info.images[i], snapshot.images[i]);
			BindImage(images[i].image_id,
			          images[i].desc.type == TextureCache::BindingType::Storage);
			if (!images[i].image_id) continue;
		}
		auto& binding = images[i];
		binding.mip_views.clear();
		const auto& resource = program.info.images[i];
		if (resource.mip_mode == ShaderRecompiler::IR::ImageMipMode::Dynamic) {
			const auto levels = binding.desc.view_info.level_count;
			EXIT_IF(resource.mip_count == 0u || resource.mip_count < levels);
			binding.mip_views.reserve(resource.mip_count);
			for (uint32_t mip = 0; mip < levels; mip++) {
				auto desc = binding.desc;
				desc.view_info.base_level += mip;
				desc.view_info.level_count = 1;
				// The shader selects the mip after applying the guest minimum LOD.
				desc.view_info.min_lod = 0;
				binding.mip_views.push_back(texture_cache.FindTexture(binding.image_id, desc));
			}
			// Only a view cut at MAX_MIP has fewer levels (ResolveTextureDesc): these have no storage.
			binding.mip_views.resize(resource.mip_count);
			binding.image_view = binding.mip_views.front();
		} else {
			PerfStats::ScopedTimer view_timer(PerfStats::Counter::BindViewNs, PerfStats::SrtProfEnabled());
			// An image keeps its views as long as it is registered.
			const auto kept = slot != nullptr && slot->view_serial == old_image.serial ? slot->view : vk::ImageView {};
			const bool check = kept && TextureSlotMemoMode() == 2;
			binding.image_view = binding.first_sample
			                         ? texture_cache.FindFirstSampleTexture(binding.image_id, binding.desc)
			                         : texture_cache.FindTexture(binding.image_id, binding.desc,
			                                                     check ? vk::ImageView {} : kept);
			if (check && binding.image_view != kept) {
				PerfStats::Add(PerfStats::Counter::RiDiffs, 1);
			}
			if (slot != nullptr) {
				slot->view_serial = old_image.serial;
				slot->view        = binding.image_view;
			}
		}
	}
}


void RenderExecutor::PrepareGraphicsBindings(std::span<PreparedBindings* const> stages,
                                             std::span<RenderColorInfo> colors) {
	bool uses_dma        = false;
	bool uses_image_heap = false;
	FindBuffers(stages);
	for (auto* stage: stages) {
		uses_dma |= stage->runtime->program->info.uses_dma;
		uses_image_heap |= stage->runtime->program->info.uses_image_heap;
	}
	if (uses_dma) {
		m_context.PrepareBda();
	}
	if (uses_image_heap) {
		PerfStats::ScopedTimer heap_timer(PerfStats::Counter::BindHeapNs, PerfStats::BindProfEnabled());
		m_context.GetImageHeap().Rebind(*this);
	}
	for (auto* stage: stages) {
		RebindImages(*stage);
	}
	auto& cache = m_context.GetTextureCache();
	for (auto& target: colors) {
		EXIT_IF(!target.image_id);
		auto& old_image = cache.m_slot_images[target.image_id];
		if (!old_image.registered || old_image.binding.needs_rebind) {
			old_image.binding = {};
			target.desc.view_info.base_level = target.guest_mip_level;
			target.desc.view_info.base_layer = target.guest_array_layer;
			target.image_id = cache.FindImage(target.desc);
			BindRenderTarget(target.image_id);
		}
	}
}

void RenderExecutor::CommitBindings(CommandBuffer&                     buffer,
                                    vk::PipelineBindPoint              pipeline_bind_point,
                                    const PipelineCache::Pipeline&     pipeline,
                                    std::span<PreparedBindings* const> prepared_bindings) {
	KYTY_PROFILER_FUNCTION();
	const bool             bind_prof = PerfStats::BindProfEnabled();
	PerfStats::ScopedTimer bind_timer(PerfStats::Counter::BindCommitNs, bind_prof);
	using BindClock      = std::chrono::steady_clock;
	const auto bind_ns   = [](BindClock::time_point start) {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(BindClock::now() - start).count());
	};
	const auto check_start = bind_prof ? BindClock::now() : BindClock::time_point {};
	auto   vk_buffer        = buffer.Handle();
	size_t image_descriptor_count = 0;
	ShaderRecompiler::IR::PushData push_data;
	bool                           has_push_data = false;
	for (const auto* prepared: prepared_bindings) {
		const auto& program = *prepared->runtime->program;
		for (auto mask = program.bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
			const auto index = std::countr_zero(mask);
			const auto count = program.bindings.descriptor_counts[index];
			if (index >= ShaderRecompiler::IR::FirstImageBinding &&
			    index <= static_cast<size_t>(BindingKind::Samplers)) {
				image_descriptor_count += count;
			}
		}
		EXIT_IF(!(pipeline.push_stages & NativeShaderStage(program.stage)));
	}
	if (pipeline.uses_image_heap) {
		m_context.GetImageHeap().Commit(buffer, pipeline_bind_point, pipeline.pipeline_layout);
	}
	if (bind_prof) {
		PerfStats::Add(PerfStats::Counter::BindCheckNs, bind_ns(check_start));
		PerfStats::Add(PerfStats::Counter::BindCommitCount, 1);
	}
	m_descriptor_images.resize(image_descriptor_count);
	m_descriptor_writes.clear();
	size_t image_cursor = 0;
	std::array<vk::DescriptorBufferInfo, 2> address_buffers;
	const auto profile_owner = pipeline_bind_point == vk::PipelineBindPoint::eCompute &&
	                           Common::GuestMemory::base && PerfStats::GuestComputeFlowEnabled()
	                               ? m_context.GuestComputeOwner() : nullptr;

	std::vector<ImageId> general_done; // images this commit already moved to General (force_general)
	for (auto* prepared: prepared_bindings) {
		const auto& program       = *prepared->runtime->program;
		auto&       descriptors   = *prepared;
		if (descriptors.gds.buffer != nullptr) {
			buffer.EndRendering();
			const auto barrier       = MakeGdsDependency(descriptors.gds.buffer);
			const auto shader_stages = ShaderPipelineStages(NativeShaderStage(program.stage));
			vk_buffer.pipelineBarrier(
			    vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eTransfer |
			        vk::PipelineStageFlagBits::eAllGraphics |
			        vk::PipelineStageFlagBits::eComputeShader,
			    shader_stages, vk::DependencyFlags {}, 0, nullptr, 1, &barrier, 0, nullptr);
		}

		const auto transit_start = bind_prof ? BindClock::now() : BindClock::time_point {};
		for (uint32_t i = 0; i < program.info.images.size(); i++) {
			auto& binding = descriptors.images[i];
			if (!binding.image_id) continue;
			auto& image = m_context.GetTextureCache().GetImage(binding.image_id);
			const auto&                 view = binding.desc.view_info;
			const ImageSubresourceRange range {view.base_level, view.level_count, view.base_layer,
			                                   view.layer_count};
			const bool storage = binding.desc.type == TextureCache::BindingType::Storage;
			if (image.binding.is_target) {
				const auto layout = image.binding.attachment_layout;
				EXIT_IF(layout == vk::ImageLayout::eUndefined);
				if (image.info.IsDepth() && !binding.first_sample) {
					const auto host_view =
					    std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
					EXIT_IF(storage || host_view == image.views.end());
					const auto aspect = host_view->info.aspect;
					if (aspect & ~DepthReadableAspects(layout)) {
						EXIT("sampling a writable depth/stencil attachment aspect\n");
					}
				}
				image.Transit(layout,
				              image.binding.attachment_access | vk::AccessFlagBits2::eShaderRead |
				                  (image.binding.shader_write ? vk::AccessFlagBits2::eShaderWrite
				                                              : vk::AccessFlags2 {}),
				              {}, vk_buffer);
			} else if (image.binding.force_general && !image.info.IsDepth()) {
				// The same whole-image transition again in this commit, with nothing recorded in
				// between, would only repeat the barrier of the image's first binding.
				const bool skip = SkipRepeatedImageBarriers();
				if (!skip || std::ranges::find(general_done, binding.image_id) == general_done.end()) {
					const vk::AccessFlags2 storage_access = image.binding.shader_write
					                                            ? vk::AccessFlagBits2::eShaderWrite
					                                            : vk::AccessFlags2 {};
					image.Transit(vk::ImageLayout::eGeneral,
					              vk::AccessFlagBits2::eShaderRead | storage_access, {}, vk_buffer);
					if (skip) {
						general_done.push_back(binding.image_id);
					}
				} else if (ImageSkipVerify::Enabled()) {
					// The skipped transition would leave every subresource General with at least its access.
					const vk::AccessFlags2 wanted = vk::AccessFlagBits2::eShaderRead |
					                                (image.binding.shader_write ? vk::AccessFlagBits2::eShaderWrite
					                                                            : vk::AccessFlags2 {});
					const auto matches = [&](const VulkanImageState& s) {
						return s.layout == vk::ImageLayout::eGeneral && (s.access_mask & wanted) == wanted;
					};
					const auto& subresources = image.backing.subresource_states;
					ImageSkipVerify::NoteCommitSkip(subresources.empty() ? matches(image.backing.state)
					                                                     : std::ranges::all_of(subresources, matches));
				}
			} else if (storage) {
				image.Transit(vk::ImageLayout::eGeneral,
				              vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
				              range, vk_buffer);
			} else {
				// An image a storage binding left in General is read there: leaving General costs a
				// layout change now and another one at its next storage binding.
				const auto layout = StorageImagesStayGeneral() && image.SampleInGeneral()
				                        ? vk::ImageLayout::eGeneral
				                        : image.ReadLayout();
				image.Transit(layout, vk::AccessFlagBits2::eShaderRead, range, vk_buffer);
			}
			binding.layout = image.backing.state.layout;
			if (profile_owner) {
				const auto& resource = program.info.images[i];
				const auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(prepared->runtime->resources->images[i]);
				std::array<uint32_t, 9> words;
				std::ranges::copy(descriptor.fields, words.begin());
				words.back() = uint32_t(binding.layout);
				const uint64_t formats = uint64_t(uint32_t(view.format)) << 32 | uint32_t(image.info.pixel_format);
				const auto& data = binding.desc.info.data;
				profile_owner->TraceComputeFlow('I', data.address, data.size, unsigned(resource.read) | unsigned(resource.written) << 1, formats, words);
			}
			if (binding.first_sample) {
				auto& companion = m_context.GetTextureCache().GetImage(image.first_sample_id);
				companion.Transit(companion.ReadLayout(), vk::AccessFlagBits2::eShaderRead, {},
				                  vk_buffer);
				binding.layout = companion.backing.state.layout;
			}
		}
		if (bind_prof) {
			PerfStats::Add(PerfStats::Counter::BindTransitNs, bind_ns(transit_start));
		}

		std::array<size_t, ShaderRecompiler::IR::ImageBindingCount> image_starts {};
		for (auto mask = program.bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
			const auto index = std::countr_zero(mask);
			const auto kind = static_cast<BindingKind>(index);
			vk::WriteDescriptorSet write {};
			write.dstBinding = ShaderRecompiler::IR::NativeBinding(program.stage, kind);
			write.descriptorType = NativeDescriptorType(kind);
			write.descriptorCount = program.bindings.descriptor_counts[index];
			const auto image_start = image_cursor;
			if (ShaderRecompiler::IR::ImageBindingResourceClass(kind) !=
			    ShaderRecompiler::IR::ImageResourceClass::None) {
				image_starts[ShaderRecompiler::IR::ImageBindingIndex(kind)] = image_start;
				image_cursor += write.descriptorCount;
			} else {
				switch (kind) {
					case BindingKind::Buffers:
						write.pBufferInfo = descriptors.buffers.data();
						break;
					case BindingKind::BdaPagetable:
					case BindingKind::FaultBuffer: {
						auto& cache = m_context.GetBufferCache();
						const auto* bda_buffer = kind == BindingKind::BdaPagetable
						                             ? cache.GetBdaPageTableBuffer()
						                             : cache.GetFaultBuffer();
						auto& view = address_buffers[kind == BindingKind::FaultBuffer];
						view = {bda_buffer->Handle(), 0, bda_buffer->Size()};
						write.pBufferInfo = &view;
						break;
					}
					case BindingKind::FlattenedSrt:
					case BindingKind::ShaderData:
					case BindingKind::SharedMemory:
					case BindingKind::Gds: {
						const vk::DescriptorBufferInfo* view = &descriptors.gds;
						if (kind == BindingKind::FlattenedSrt) {
							view = &descriptors.flattened_srt;
						} else if (kind == BindingKind::ShaderData) {
							view = &descriptors.shader_data_buffer;
						} else if (kind == BindingKind::SharedMemory) {
							view = &descriptors.shared_memory;
						}
						EXIT_IF(view->buffer == nullptr);
						write.pBufferInfo = view;
						break;
					}
					case BindingKind::Samplers:
						for (const auto sampler: descriptors.samplers) {
							m_descriptor_images[image_cursor++] = {sampler, nullptr, vk::ImageLayout::eUndefined};
						}
						break;
					case BindingKind::Count: EXIT("invalid descriptor binding kind");
				}
			}
			if (image_cursor != image_start) {
				write.pImageInfo = m_descriptor_images.data() + image_start;
			}
			m_descriptor_writes.push_back(write);
		}
		for (uint32_t i = 0; i < program.info.images.size(); ++i) {
			const auto& resource = program.info.images[i];
			if (resource.null_fallback) {
				EXIT_IF(descriptors.images[i].image_id);
				continue;
			}
			const auto& texture = descriptors.images[i];
			if (resource.heap) continue;
			const auto kind = *ShaderRecompiler::IR::DescriptorBindingForImage(resource);
			const auto start = image_starts[ShaderRecompiler::IR::ImageBindingIndex(kind)] +
			                   resource.descriptor_index;
			for (uint32_t mip = 0; mip < resource.mip_count; ++mip) {
				EXIT_IF(!m_context.GetGraphics().null_descriptor_enabled && !texture.image_id);
				m_descriptor_images[start + mip] = MakeImageInfo(texture, mip);
			}
		}

		if (program.bindings.UsesPushData()) {
			std::ranges::copy(prepared->shader_data,
			                  push_data.dwords.begin() + program.bindings.push_data_start_dword);
			has_push_data = true;
		}
	}

	if (has_push_data) {
		vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0,
		                        sizeof(push_data), push_data.dwords.data());
	}

	const auto push_start = bind_prof ? BindClock::now() : BindClock::time_point {};
	if (bind_prof) {
		uint64_t descriptors = 0;
		for (const auto& write: m_descriptor_writes) {
			descriptors += write.descriptorCount;
		}
		PerfStats::Add(PerfStats::Counter::BindWriteCount, m_descriptor_writes.size());
		PerfStats::Add(PerfStats::Counter::BindDescriptorCount, descriptors);
	}
	if (!m_descriptor_writes.empty()) {
		if (pipeline.uses_push_descriptors) {
			vk_buffer.pushDescriptorSetKHR(pipeline_bind_point, pipeline.pipeline_layout, 0,
			                               static_cast<uint32_t>(m_descriptor_writes.size()),
			                               m_descriptor_writes.data());
		} else {
			const auto set = m_context.GetDescriptorHeap().Commit(pipeline.descriptor_set_layout);
			for (auto& write: m_descriptor_writes) {
				write.dstSet = set;
			}
			m_context.GetGraphics().device.updateDescriptorSets(
			    static_cast<uint32_t>(m_descriptor_writes.size()), m_descriptor_writes.data(), 0,
			    nullptr);
			vk_buffer.bindDescriptorSets(pipeline_bind_point, pipeline.pipeline_layout, 0, 1, &set,
			                             0, nullptr);
		}
	}
	if (bind_prof) {
		PerfStats::Add(PerfStats::Counter::BindPushNs, bind_ns(push_start));
	}
}

} // namespace Libs::Graphics
