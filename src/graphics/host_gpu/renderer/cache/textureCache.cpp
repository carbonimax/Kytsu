#include <set>
#include <stdexcept>
#include "graphics/host_gpu/renderer/cache/textureCache.h"

#include "graphics/host_gpu/renderer/cache/textureTrackRange.h"

#include "common/alignment.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "graphics/host_gpu/memTrackProf.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/image/tiler.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "kernel/memory.h"
#include "graphics/host_gpu/guestStacks.h"
#include "fex/fexGuest.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "common/guestMemory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fmt/format.h>
#include <limits>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <vulkan/vulkan_format_traits.hpp>
#include <xxhash.h>

namespace Libs::Graphics {

static_assert(TRACKER_PAGE_SIZE == kTrackPage);

namespace {

constexpr uint64_t NumFramesBeforeRemoval = 16;
// Largest GPU-written tiled image (in texels) that is written back to guest memory on submit.
constexpr uint64_t SmallTiledReadbackTexels = 64 * 64;

// Clear new multisampled color images to zero (KYTY_MSAA_ZERO_INIT=0 disables). They never
// upload guest memory (InitializeImage returns early), so unless a guest clear is materialized
// they start with whatever the host allocation held, e.g. recycled VRAM in transient targets.
// Zero matches what the guest sees after a CMASK fast clear to zero.
bool MsaaZeroInit() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_MSAA_ZERO_INIT");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}();
	return enabled;
}

// KYTY_TC_LOCK_ORDER=1 (default 0): image downloads under m_lock never wait for priority
// operations. Those operations deliver guest labels (KYTY_EOP_AT_GPU) through InvalidateMemory,
// which takes m_lock, so the wait could deadlock; the download takes a buffer of its own instead.
// Default 1 under the FEX identity view (guest_identity), set before any thread: its labels are
// delivered by priority operations too. An explicit value still wins.
bool TcLockOrder() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TC_LOCK_ORDER");
		return value != nullptr ? std::strtol(value, nullptr, 10) != 0 : Common::GuestMemory::guest_identity;
	}();
	return enabled;
}

// KYTY_TEXCACHE_OVERLAP_INVALIDATE (default 1, =0 turns it off): every GPU image write takes an order stamp, and a
// raw/BC alias publishes the older of two GPU-written images first, so the newer bytes land last.
bool OverlapWriteOrder() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TEXCACHE_OVERLAP_INVALIDATE");
		return value == nullptr || std::strtol(value, nullptr, 10) != 0;
	}();
	return enabled;
}

bool StampGpuWrites() {
	return GpuCapture::StampWrites() || OverlapWriteOrder();
}

bool AllLayers(const Image& image, uint32_t base_layer, uint32_t layer_count) {
	return image.info.IsVolume() || (base_layer == 0 && layer_count >= image.info.resources.layers);
}

// KYTY_IMAGE_CHURN_OPT: 0 = off, 1 = on (default), 2 = on and verify against guest bytes.
uint32_t ImageChurnOpt() {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<uint32_t>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_IMAGE_CHURN_OPT");
		return value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
	}));
	return mode;
}

// Hashes at most one tracker page of guest backing.
[[nodiscard]] uint64_t HashBackingMemory(uint64_t address, uint64_t size) {
	std::array<uint8_t, TRACKER_PAGE_SIZE> bytes;
	if (!LibKernel::Memory::TryReadBacking(address, bytes.data(), size)) {
		EXIT("TextureCache: failed to hash guest backing\n");
	}
	return XXH3_64bits(bytes.data(), size);
}

[[nodiscard]] bool DecodeColorClear(const TextureCache::ImageDesc& desc, uint8_t code,
                                  vk::ClearColorValue& clear) {
	const auto& metadata = desc.info.metadata;
	const auto  format   = desc.info.IsDepth()
	                           ? TextureGetSurfaceFormatInfo(desc.info.guest_format).vk_format
	                           : desc.view_info.format;
	const bool  cmask    = metadata.kind == ImageMetadataKind::Cmask;
	// PS5 DCC fast clears to the CB_COLOR_CLEAR_WORD value fill the keys with 0x10, not the
	// GFX10 0x20.
	if (cmask ? code == 0 : (code == 0x20 || code == 0x10)) {
		// Register clears belong to the color buffer; the texture pipe cannot decode them.
		return desc.type == TextureCache::BindingType::RenderTarget &&
		       metadata.clear_register_valid &&
		       DecodePackedColorClear(format, metadata.clear_word, clear);
	}
	if (cmask) {
		return false;
	}
	switch (code) {
		case 0x00:
		case 0x40:
		case 0x80:
		case 0xc0: break;
		default: return false;
	}
	clear = {};
	if (code == 0x00) {
		return true;
	}
	switch (format) {
		case vk::Format::eR8Unorm:
		case vk::Format::eR8G8Unorm:
		case vk::Format::eR8G8B8A8Unorm:
		case vk::Format::eR8G8B8A8Srgb:
		case vk::Format::eB8G8R8A8Unorm:
		case vk::Format::eB8G8R8A8Srgb:
		case vk::Format::eA2B10G10R10UnormPack32:
		case vk::Format::eA2R10G10B10UnormPack32:
		case vk::Format::eR5G6B5UnormPack16:
		case vk::Format::eA1R5G5B5UnormPack16:
		case vk::Format::eR4G4B4A4UnormPack16:
		case vk::Format::eR16Unorm:
		case vk::Format::eR16G16Unorm:
		case vk::Format::eR16G16B16A16Unorm:
		case vk::Format::eR16Sfloat:
		case vk::Format::eR16G16Sfloat:
		case vk::Format::eR16G16B16A16Sfloat:
		case vk::Format::eR32Sfloat:
		case vk::Format::eR32G32Sfloat:
		case vk::Format::eR32G32B32A32Sfloat:
		case vk::Format::eB10G11R11UfloatPack32:
		case vk::Format::eR8Snorm:
		case vk::Format::eR8G8Snorm:
		case vk::Format::eR8G8B8A8Snorm:
		case vk::Format::eB8G8R8A8Snorm:
		case vk::Format::eA2B10G10R10SnormPack32:
		case vk::Format::eR16Snorm:
		case vk::Format::eR16G16Snorm:
		case vk::Format::eR16G16B16A16Snorm:
		case vk::Format::eR8Uint:
		case vk::Format::eR8G8Uint:
		case vk::Format::eR8G8B8A8Uint:
		case vk::Format::eA2B10G10R10UintPack32:
		case vk::Format::eR16Uint:
		case vk::Format::eR16G16Uint:
		case vk::Format::eR16G16B16A16Uint:
		case vk::Format::eR32Uint:
		case vk::Format::eR32G32Uint:
		case vk::Format::eR32G32B32A32Uint:
		case vk::Format::eR8Sint:
		case vk::Format::eR8G8Sint:
		case vk::Format::eR8G8B8A8Sint:
		case vk::Format::eR16Sint:
		case vk::Format::eR16G16Sint:
		case vk::Format::eR16G16B16A16Sint:
		case vk::Format::eR32Sint:
		case vk::Format::eR32G32Sint:
		case vk::Format::eR32G32B32A32Sint: break;
		default: return false;
	}
	const float          rgb   = (code & 0x80u) != 0 ? 1.0f : 0.0f;
	const float          alpha = (code & 0x40u) != 0 ? 1.0f : 0.0f;
	std::array<float, 4> channels {rgb, rgb, rgb, alpha};
	if (!metadata.dcc_alpha_msb) {
		std::swap(channels[0], channels[3]);
	}
	// DCC clear decoding clamps missing lanes before applying the format swizzle.
	const auto components = vk::componentCount(format);
	if (components == 1) {
		channels[0] = channels[3];
	} else if (components == 2) {
		channels[1] = channels[3];
	}
	switch (format) {
		case vk::Format::eB8G8R8A8Unorm:
		case vk::Format::eB8G8R8A8Srgb:
		case vk::Format::eB8G8R8A8Snorm:
		case vk::Format::eA2R10G10B10UnormPack32:
		case vk::Format::eA1R5G5B5UnormPack16:
		case vk::Format::eR5G6B5UnormPack16: std::swap(channels[0], channels[2]); break;
		case vk::Format::eR4G4B4A4UnormPack16:
			std::reverse(channels.begin(), channels.end());
			break;
		default: break;
	}
	clear.float32 = channels;
	const std::string_view numeric = vk::componentNumericFormat(format, 0);
	if (numeric == "UINT" || numeric == "SINT") {
		for (uint8_t i = 0; i < components; i++) {
			const auto component  = vk::packed(format) != 0 ? components - 1 - i : i;
			const auto value_bits = vk::componentBits(format, static_cast<uint8_t>(component)) -
			                        (numeric == "SINT" ? 1u : 0u);
			clear.uint32[i]       = channels[i] != 0.0f ? UINT32_MAX >> (32u - value_bits) : 0u;
		}
	}
	return true;
}

} // namespace

TextureCache::TextureCache(GraphicContext& graphics, CommandScheduler& scheduler,
                           PageManager& page_manager, BufferCache& buffer_cache)
    : m_graphics(graphics), m_scheduler(scheduler), m_page_manager(page_manager),
      m_blit_helper(graphics, scheduler),
      m_tiler(graphics, scheduler, buffer_cache.GetUtilityBuffer(MemoryUsage::Stream)),
      m_buffer_cache(buffer_cache), m_readback_linear_images(Config::ReadbackLinearImagesEnabled()),
      m_readback_tiled_images(Config::ReadbackTiledImagesEnabled()),
      m_readback_storage_images(Config::ReadbackStorageImagesEnabled()),
      m_fill_clear_d16([] {
	      const char* value = std::getenv("KYTY_FILL_CLEAR_D16");
	      return value == nullptr || std::strcmp(value, "0") != 0;
      }()),
      m_depth_clear_skip_upload([] {
	      const char* value = std::getenv("KYTY_DEPTH_CLEAR_SKIP_UPLOAD");
	      return value == nullptr || std::strcmp(value, "0") != 0;
      }()) {
	if (m_graphics.CanReportMemoryUsage()) {
		constexpr int64_t GiB = 1024ll * 1024 * 1024;
		const auto        budget =
		    static_cast<int64_t>(std::min<uint64_t>(m_graphics.GetTotalMemoryBudget(), INT64_MAX));
		const auto threshold = std::min<int64_t>(budget, 8 * GiB);
		m_pressure_gc_memory = static_cast<uint64_t>(
		    std::max<int64_t>(std::min(budget - 6 * threshold / 10, budget - GiB), GiB + GiB / 2));
		m_critical_gc_memory = static_cast<uint64_t>(
		    std::max<int64_t>(std::min(budget - 2 * threshold / 10, budget - GiB / 2), 3 * GiB));
		m_trigger_gc_memory = static_cast<uint64_t>(std::max<int64_t>((budget - threshold) / 2, 0));
	}
}

TextureCache::~TextureCache() {
	m_slot_images.ForEach([&](ImageId id, const Image& image) {
		if (image.registered) {
			UnregisterImage(id);
		}
	});
}

bool TextureCache::SameBacking(const ImageInfo& cached, const ImageInfo& requested,
                               bool exact_format) {
	if (cached.data.address != requested.data.address) {
		return false;
	}
	if (cached.data.size != requested.data.size) {
		return false;
	}
	if (cached.extent != requested.extent) {
		return false;
	}
	if (cached.resources.levels < requested.resources.levels ||
	    cached.resources.layers < requested.resources.layers) {
		return false;
	}
	if (cached.samples != requested.samples) {
		return false;
	}
	if (cached.bytes_per_block != requested.bytes_per_block) {
		return false;
	}
	if (cached.tile_mode != requested.tile_mode) {
		return false;
	}
	if (cached.GetColorTransform() != requested.GetColorTransform()) {
		return false;
	}
	if (!ImageViewOps::FormatsCompatible(cached.pixel_format, requested.pixel_format) ||
	    cached.type != requested.type) {
		return false;
	}
	if (exact_format && cached.pixel_format != requested.pixel_format) {
		return false;
	}
	return true;
}

int32_t TextureCache::AliasClassSlot(const ImageInfo& info, bool block) noexcept {
	const auto tile = static_cast<uint32_t>(info.tile_mode);
	if (info.samples != 1 || tile >= kAliasTiles || info.bytes_per_block >= kAliasBytes) {
		return -1;
	}
	return static_cast<int32_t>(((block ? kAliasTiles : 0u) + tile) * kAliasBytes + info.bytes_per_block);
}

void TextureCache::CountAliasClass(const ImageInfo& info, int32_t delta) noexcept {
	if (const auto slot = AliasClassSlot(info, info.IsBlock()); slot >= 0) {
		m_alias_class_count[slot] += static_cast<uint32_t>(delta);
	}
}

// BcAlias::Matches needs both images single-sample, of opposite block class, with the same tile
// mode and bytes per block. A description outside the counted classes is not proven.
bool TextureCache::NoAliasPossible(const ImageInfo& requested) const noexcept {
	if (requested.samples != 1) {
		return true;
	}
	const auto slot = AliasClassSlot(requested, !requested.IsBlock());
	return slot >= 0 && m_alias_class_count[slot] == 0;
}

TextureCache::BindingType TextureCache::UploadBinding(const Image& image) {
	if (image.info.IsDepth()) {
		if (image.info.tile_mode == Prospero::TileMode::kDepth ||
		    image.info.tile_mode == Prospero::TileMode::kLinear) {
			return BindingType::DepthTarget;
		}
		return BindingType::Texture;
	}
	if (image.usage.render_target) {
		return BindingType::RenderTarget;
	}
	if (image.usage.video_out) {
		return BindingType::VideoOut;
	}
	return BindingType::Texture;
}

ImageId TextureCache::InsertImage(const ImageInfo& info) {
	auto id = m_slot_images.insert(m_graphics, m_scheduler, info);
	// Out of device memory: release idle images and try again before giving up.
	while (info.pixel_format != vk::Format::eUndefined &&
	       m_slot_images[id].backing.image == nullptr) {
		m_slot_images.erase(id);
		if (!ReleaseIdleImages(info.data)) {
			EXIT("failed to create image: extent=%ux%ux%u format=%d layers=%u levels=%u\n",
			     info.extent.width, info.extent.height, info.extent.depth,
			     static_cast<int>(info.pixel_format), info.IsVolume() ? 1u : info.resources.layers,
			     info.resources.levels);
		}
		id = m_slot_images.insert(m_graphics, m_scheduler, info);
	}
	m_high_image_slot=std::max(m_high_image_slot,id.index+1);
	RegisterImage(id);
	return id;
}

// Frees images not used this frame, oldest first, until the requested size is released. GPU
// writes are downloaded first, as the garbage collector does under pressure. Their backings are
// released once the GPU has finished with them, so the next allocation can take their memory.
bool TextureCache::ReleaseIdleImages(GuestRange requested) {
	if (!m_scheduler.Active() || m_gc_tick == 0) {
		return false;
	}
	std::vector<ImageId> candidates;
	m_lru_cache.ForEachItemBelow(m_gc_tick - 1, [&](ImageId id) { candidates.push_back(id); });
	std::vector<ImageId> released;
	uint64_t             released_size = 0;
	for (const auto id: candidates) {
		if (released_size >= requested.size) {
			break;
		}
		auto* image = m_slot_images.try_get(id);
		if (image == nullptr || !image->registered || image->depth_id ||
		    image->backing.image == nullptr || image->tick_accessed_last == m_gc_tick ||
		    image->heap_refs.load(std::memory_order_relaxed) != 0u || image->binding.is_bound ||
		    image->binding.is_target || image->usage.video_out ||
		    image->Overlaps(requested.address, requested.size)) {
			continue;
		}
		// An edge write means the guest reused the memory: free the image without download.
		ResolveEdgeWrites(id, *image);
		if (image->SafeToDownload() && (image->info.HasStencil() || !DownloadEvictedImage(id))) {
			continue;
		}
		released_size += image->AccountedSize();
		released.push_back(id);
		EvictImage(id);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureEvictions);
	}
	if (released.empty()) {
		return false;
	}
	// FreeImage erases the slots at a later operation boundary; Wait does not reach one.
	const auto tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(tick);
	m_scheduler.WaitPriorityOperations(tick);
	for (const auto id: released) {
		m_slot_images[id].ReleaseBacking();
	}
	return true;
}

void TextureCache::RegisterImage(ImageId id) {
	auto& image = m_slot_images[id];
	const auto& data  = image.info.data;
	if (image.registered || data.Empty()) {
		EXIT("TextureCache: invalid image registration\n");
	}
	m_image_index_epoch++;
	if (data.size > UINT32_MAX) {
		EXIT("TextureCache: image larger than 4 GiB\n");
	}
	const BucketEntry entry {
	    .address = data.address, .size = static_cast<uint32_t>(data.size), .id = id};
	m_image_presence.Add(data.address, data.size);
	// Another use of the memory of an evicted depth image or of its HTile.
	EraseEvictedClears(data);
	for (auto it = m_evicted_clears.begin(); it != m_evicted_clears.end();) {
		const auto& depth = (it++)->second.depth;
		if (depth != data && image.Overlaps(depth.address, depth.size)) {
			EraseEvictedClears(GuestRange {std::prev(it)->second.htile});
		}
	}
	ForEachPage(data.address, data.size, [this, &entry](uint64_t page) {
		m_image_page_table[page].entries.push_back(entry);
	});
	image.registered = true;
	CountAliasClass(image.info, 1);
	image.lru_id     = m_lru_cache.Insert(id, m_gc_tick);
	m_total_used_memory += image.AccountedSize();
}

void TextureCache::UnregisterImage(ImageId id) {
	auto& image = m_slot_images[id];
	image.HeapChanged();
	UntrackImage(id);
	m_image_index_epoch++;
	ForEachPage(image.info.data.address, image.info.data.size, [this, id](uint64_t page) {
		auto* bucket = m_image_page_table.Find(page);
		if (bucket == nullptr) {
			EXIT("TextureCache: image missing from page owner index\n");
		}
		auto&      entries = bucket->entries;
		const auto entry   = std::ranges::find(entries, id, &BucketEntry::id);
		if (entry == entries.end()) {
			EXIT("TextureCache: image missing from page owner index\n");
		}
		entries.erase(entry);
	});
	m_image_presence.Remove(image.info.data.address, image.info.data.size);
	m_lru_cache.Free(image.lru_id);
	m_total_used_memory -= image.AccountedSize();
	CountAliasClass(image.info, -1);
	image.registered = false;
}

void TextureCache::EvictImage(ImageId id) {
	const auto&       image    = m_slot_images[id];
	const auto        depth    = image.info.data;
	const auto        htile    = image.info.metadata.range;
	const auto        metadata = m_surface_metas.find(htile.address);
	const bool        owned    = !image.depth_id && image.info.IsDepth() && htile.Valid() &&
	                             image.info.metadata.kind == ImageMetadataKind::Htile &&
	                             metadata != m_surface_metas.end() &&
	                             metadata->second.depth_address == depth.address;
	std::bitset<8192> clear_mask;
	if (owned) {
		clear_mask = metadata->second.clear_mask;
	}
	FreeImage(id);
	// The state stays live while another depth image of the surface remains.
	if (!owned || m_surface_metas.contains(htile.address)) {
		return;
	}
	bool aliased = false;
	ForEachImageInRegion(htile.address, htile.size, [&](ImageId, Image&) { aliased = true; });
	if (aliased) {
		return;
	}
	EraseEvictedClears(htile);
	m_evicted_clears[htile.address] = {depth, htile, clear_mask};
	m_image_presence.Add(htile.address, htile.size);
}

void TextureCache::EraseEvictedClears(const GuestRange& htile) {
	if (m_evicted_clears.empty() || htile.size == 0) {
		return;
	}
	const auto last  = m_evicted_clears.lower_bound(htile.End());
	auto       first = m_evicted_clears.lower_bound(htile.address);
	if (first != m_evicted_clears.begin() && std::prev(first)->second.htile.End() > htile.address) {
		--first;
	}
	for (auto it = first; it != last; ++it) {
		m_image_presence.Remove(it->second.htile.address, it->second.htile.size);
	}
	m_evicted_clears.erase(first, last);
}

void TextureCache::DropEvictedClears(uint64_t address, uint64_t size) {
	if (!m_image_presence.MayHold(address, size)) {
		return;
	}
	std::scoped_lock lock {m_lock};
	EraseEvictedClears({address, size});
}

void TextureCache::DeleteImage(ImageId id, bool retired) {
	auto& image = m_slot_images[id];
	if (!image.registered) {
		return;
	}
	ReleaseFirstSample(image);
	if (RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::NoteDrop(image.info.data.address, image.info.data.size);
	}
	for (auto& mirror : m_guest_sampled_images) {
		if (mirror.id == id) mirror.id = {};
	}
	const bool release_now = retired && !image.info.IsDepth() && !image.info.HasStencil() &&
	                         !image.depth_id && image.stencil_ids.empty() && !image.binding.is_bound &&
	                         !image.usage.render_target && !image.usage.video_out &&
	                         image.heap_refs.load(std::memory_order_relaxed) == 0;
	if (image.depth_id) {
		std::erase(m_slot_images[image.depth_id].stencil_ids, id);
	} else {
		// Detach first: deleting each association also unlinks it from its depth owner.
		for (const auto association: std::exchange(image.stencil_ids, {})) {
			FreeImage(association);
		}
	}
	m_download_images.erase(id);
	if (image.info.IsDepth() && !image.depth_id) {
		// HTile clear state belongs to the guest depth surface, not to one native image: a title
		// alternates D32 and D32S8 bindings with separate HTiles and clears each while the other
		// is bound. Keep the state while another HTile depth image of the surface remains; a
		// non-depth replacement still drops it. Entries another surface rebound are its own.
		const auto surface  = image.info.data.address;
		bool       retained = false;
		for (const auto other: FindImagesInRegion(surface, image.info.data.size)) {
			const auto* owner = m_slot_images.try_get(other);
			retained |= other != id && owner != nullptr && owner->registered && !owner->depth_id &&
			            owner->info.IsDepth() &&
			            owner->info.metadata.kind == ImageMetadataKind::Htile &&
			            owner->info.data.address == surface;
		}
		if (!retained) {
			std::erase_if(m_surface_metas, [&](const auto& metadata) {
				return metadata.second.depth_address == surface;
			});
		}
	}
	UnregisterImage(id);
	if (m_scheduler.Active() && !release_now) {
		DeferImageRelease(id, image.AccountedSize());
	} else {
		m_slot_images.erase(id);
	}
}

void TextureCache::ReleaseFirstSample(Image& image) {
	const auto companion = std::exchange(image.first_sample_id, {});
	if (!companion) {
		return;
	}
	const auto size = m_slot_images[companion].AccountedSize() / image.info.samples;
	m_total_used_memory -= size;
	if (m_scheduler.Active()) {
		DeferImageRelease(companion, size);
	} else {
		m_slot_images.erase(companion);
	}
}

void TextureCache::DeferImageRelease(ImageId id, uint64_t size) {
	m_retired_memory.fetch_add(size, std::memory_order_relaxed);
	m_scheduler.DeferRelease([this, id, size] {
		m_retired_memory.fetch_sub(size, std::memory_order_relaxed);
		m_slot_images.erase(id);
	});
}

void TextureCache::ReleaseRetiredImages() {
	const auto retired = m_retired_memory.load(std::memory_order_relaxed);
	m_retired_floor    = std::min(m_retired_floor, retired);
	if (retired - m_retired_floor <= m_pressure_gc_memory / 4) {
		return;
	}
	const auto start = std::chrono::steady_clock::now();
	m_scheduler.Finish();
	// Where releases follow the submission's fence, Finish can return just before it signals.
	m_scheduler.WaitRetired(m_scheduler.CurrentTick() - 1);
	m_scheduler.PopPendingOperations();
	// What the wait could not free must not make every packet wait again.
	m_retired_floor     = m_retired_memory.load(std::memory_order_relaxed);
	const auto wait     = std::chrono::steady_clock::now() - start;
	const auto wait_us  = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(wait).count());
	auto&      total    = m_retired_releases;
	total.wait_us      += wait_us;
	total.max_pending   = std::max(total.max_pending.load(), retired);
	if (total.count++ < 16) {
		LOGF("TextureCache: waited %" PRIu64 " us to release %" PRIu64 " MiB of replaced images (%" PRIu64 " MiB remain)\n",
		     wait_us, retired >> 20u, m_retired_floor >> 20u);
	}
}

void TextureCache::FreeImage(ImageId id, bool retired) {
	m_slot_images[id].ClearGpuModified();
	DeleteImage(id, retired);
}

void TextureCache::MarkAsMaybeDirty(ImageId id, Image& image) {
	if (RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::NoteDirty(image, RefreshProf::Edge, 0, 0);
	}
	// KYTY_FEX_FIXTURE_ALIAS_READ: the edge hash reads the backing raw, with no freshness proof; the image refreshes instead.
	if (Common::GuestMemory::AliasReadFixture()) {
		image.MarkCpuDirty();
	} else {
		image.MarkMaybeCpuDirty();
	}
	UntrackImage(id);
}

void TextureCache::TrackImage(ImageId id) {
	auto& image = m_slot_images[id];
	if (!image.registered || !m_scheduler.Context().GuestDrawAttachmentSnapshot(image.info.data.address, image.info.data.size).empty()) {
		return;
	}
	const auto image_begin = image.info.data.address;
	const auto image_end   = image.info.data.End();
	if (image_begin == image.track_addr && image_end == image.track_addr_end) {
		return;
	}
	if (!image.IsTracked()) {
		m_page_manager.UpdatePageWatchers<true>(image_begin, image.info.data.size);
	} else {
		if (image_begin < image.track_addr) {
			m_page_manager.UpdatePageWatchers<true>(image_begin, image.track_addr - image_begin);
		}
		if (image.track_addr_end < image_end) {
			m_page_manager.UpdatePageWatchers<true>(image.track_addr_end,
			                                        image_end - image.track_addr_end);
		}
	}
	image.track_addr     = image_begin;
	image.track_addr_end = image_end;
	MarkDirtyIfEdgesModified(image);
	image.head_hash = 0;
	image.tail_hash = 0;
}

void TextureCache::UntrackImage(ImageId id) {
	auto& image = m_slot_images[id];
	if (!image.IsTracked()) {
		return;
	}
	const auto address   = image.track_addr;
	const auto size      = TrackedBytes(image.track_addr, image.track_addr_end);
	image.track_addr     = 0;
	image.track_addr_end = 0;
	if (size != 0) {
		m_page_manager.UpdatePageWatchers<false>(address, size);
	}
}

void TextureCache::UntrackImageFrom(ImageId id, uint64_t address) {
	auto&      image = m_slot_images[id];
	const auto from  = std::max(address, image.track_addr);
	if (!image.IsTracked() || from >= image.track_addr_end) {
		return;
	}
	m_page_manager.UpdatePageWatchers<false>(from, image.track_addr_end - from);
	image.track_addr_end = from;
	if (image.track_addr_end == image.track_addr) {
		image.track_addr     = 0;
		image.track_addr_end = 0;
	}
	image.HeapChanged();
}

void TextureCache::UntrackImageHead(ImageId id) {
	auto&      image = m_slot_images[id];
	const auto begin = image.info.data.address;
	if (!image.IsTracked() || begin < image.track_addr) {
		return;
	}
	const auto released = ReleaseTrackedHead(begin, image.track_addr, image.track_addr_end);
	const auto boundary = Common::AlignDown(begin + TRACKER_PAGE_SIZE, TRACKER_PAGE_SIZE);
	// Biased ARM view: a raw backing read has no freshness proof (see MarkAsMaybeDirty); the hash stays 0, no edge compare.
	if (Common::GuestMemory::base == 0 && !Common::GuestMemory::AliasReadFixture()) {
		image.head_hash = HashBackingMemory(begin, boundary - begin);
	}
	image.track_addr     = released.track_begin;
	image.track_addr_end = released.track_end;
	image.HeapChanged();
	if (image.track_addr == image.track_addr_end) {
		MarkAsMaybeDirty(id, image);
	}
	if (released.size != 0) {
		m_page_manager.UpdatePageWatchers<false>(released.address, released.size);
	}
}

void TextureCache::UntrackImageTail(ImageId id) {
	auto&      image = m_slot_images[id];
	const auto end   = image.info.data.End();
	if (!image.IsTracked() || image.track_addr_end < end) {
		return;
	}
	const auto released = ReleaseTrackedTail(end, image.track_addr, image.track_addr_end);
	const auto boundary = Common::AlignDown(end, TRACKER_PAGE_SIZE);
	if (Common::GuestMemory::base == 0 && !Common::GuestMemory::AliasReadFixture()) {
		image.tail_hash = HashBackingMemory(boundary, end - boundary);
	}
	image.track_addr     = released.track_begin;
	image.track_addr_end = released.track_end;
	image.HeapChanged();
	if (image.track_addr == image.track_addr_end) {
		MarkAsMaybeDirty(id, image);
	}
	if (released.size != 0) {
		m_page_manager.UpdatePageWatchers<false>(released.address, released.size);
	}
}

void TextureCache::ResolveEdgeWrites(ImageId id, Image& image) {
	if (image.IsGpuModified() && image.IsMaybeCpuDirty()) {
		TrackImage(id);
		if (image.IsMaybeCpuDirty()) {
			image.ResolveMaybeCpuHash(image.HashGuestEdges());
		}
	}
	MarkDirtyIfEdgesModified(image);
}

void TextureCache::MarkDirtyIfEdgesModified(Image& image) {
	// PS5: readback writes a GPU-written image's own bytes over its edge pages without a fault.
	if (image.IsGpuModified() &&
	    (m_readback_linear_images || m_readback_tiled_images || m_readback_storage_images)) {
		return;
	}
	const auto begin = image.info.data.address;
	const auto end   = image.info.data.End();
	if (image.head_hash != 0) {
		const auto head_end = Common::AlignDown(begin + TRACKER_PAGE_SIZE, TRACKER_PAGE_SIZE);
		if (HashBackingMemory(begin, head_end - begin) != image.head_hash) {
			image.MarkCpuDirty();
		}
	}
	if (image.tail_hash != 0) {
		const auto tail_begin = Common::AlignDown(end, TRACKER_PAGE_SIZE);
		if (HashBackingMemory(tail_begin, end - tail_begin) != image.tail_hash) {
			image.MarkCpuDirty();
		}
	}
}

void TextureCache::TrackImageDownload(ImageId id, Image& image) {
	// Small tiled targets are written back too: games read GPU results such as reductions and
	// simulation state from them on the CPU (PPSA04263 keeps the origin of its ocean wave grid
	// in a 1x1 R32G32 target, and its water physics read it to sample the wave heights).
	const auto& info   = image.info;
	const auto  texels = static_cast<uint64_t>(info.extent.width) * info.extent.height *
	                     info.extent.depth * info.resources.layers;
	if (info.IsTiled() ? m_readback_tiled_images && texels <= SmallTiledReadbackTexels
	                   : m_readback_linear_images) {
		m_download_images.insert(id);
	}
}

TextureCache::ImageIds TextureCache::FindImagesInRegion(uint64_t address, uint64_t size) const {
	ImageIds                  result;
	ImagePageTable::PageRange pages {};
	if (!ImagePageTable::TryGetPageRange(address, size, pages)) {
		return result;
	}
	// An image is listed once: from the first page it shares with the region.
	const uint64_t first_page = address >> ImagePageTable::kPageBits;
	ForEachPage(address, size, [&](uint64_t page) {
		const auto* bucket = m_image_page_table.Find(page);
		if (bucket == nullptr) {
			return;
		}
		for (const auto& entry: bucket->entries) {
			if (page == std::max(first_page, entry.address >> ImagePageTable::kPageBits) &&
			    entry.Overlaps(address, size)) {
				result.push_back(entry.id);
			}
		}
	});
	return result;
}

TextureCache::ImageIds TextureCache::FindImagesInPages(uint64_t address, uint64_t size) const {
	const auto begin = Common::AlignDown(address, TRACKER_PAGE_SIZE);
	return FindImagesInRegion(begin, Common::AlignUp(address + size, TRACKER_PAGE_SIZE) - begin);
}

// FindImage enumerated the owners of every 1 MiB page of the requested range on each lookup,
// which showed up in GPU-thread profiles. The candidate list of a
// range only changes when an image is registered or unregistered (or a registered record's range
// is rewritten), so recent lists are reused while none of that happened; the candidates are then
// examined exactly as before.
const std::vector<ImageId>& TextureCache::FindImageCandidates(uint64_t address, uint64_t size) {
	const auto hash  = (address >> 8u) * 0x9E3779B97F4A7C15ull ^ size * 0xC2B2AE3D27D4EB4Full;
	auto&      entry = m_candidate_cache[(hash >> 58u) & (m_candidate_cache.size() - 1)];
	if (entry.epoch != m_image_index_epoch || entry.address != address || entry.size != size) {
		if (PerfStats::TexIndexStatsEnabled()) [[unlikely]] {
			PerfStats::Add(PerfStats::Counter::TiCandRebuilt, 1);
		}
		entry.ids.clear();
		for (const auto id: FindImagesInRegion(address, size)) {
			entry.ids.push_back(id);
		}
		entry.address = address;
		entry.size    = size;
		entry.epoch   = m_image_index_epoch;
	}
	return entry.ids;
}

void TextureCache::ValidateImageDesc(const ImageDesc& desc) const {
	ImageOps::Validate(desc.info);
	if (desc.view_info.format == vk::Format::eUndefined || desc.view_info.level_count == 0 ||
	    desc.view_info.layer_count == 0 ||
	    desc.view_info.base_level >= desc.info.resources.levels ||
	    desc.view_info.level_count > desc.info.resources.levels - desc.view_info.base_level ||
	    (!desc.info.IsVolume() &&
	     (desc.view_info.base_layer >= desc.info.resources.layers ||
	      desc.view_info.layer_count > desc.info.resources.layers - desc.view_info.base_layer))) {
		EXIT("TextureCache: invalid image view description\n");
	}
	if (desc.type == BindingType::DepthTarget && !IsSupportedDepthTargetFormat(desc.info)) {
		EXIT("TextureCache: unsupported depth image description\n");
	}
	if (desc.type == BindingType::VideoOut && !IsSupportedVideoOutFormat(desc.info)) {
		EXIT("TextureCache: unsupported video-out image description\n");
	}
	if (desc.type == BindingType::VideoOut &&
	    desc.info.metadata.compression == VideoOutCompression::Unsupported) {
		EXIT("TextureCache: unsupported compressed video-out description\n");
	}
}

void TextureCache::RefreshCopySource(ImageId id) {
	auto& image = m_slot_images[id];
	RefreshImage(id);
	if (image.IsDefinitelyCpuDirty()) {
		EXIT("TextureCache: image copy source remained CPU-dirty after refresh\n");
	}
}

bool TextureCache::CopyD16(Image& destination, Image& source) {
	// Converts guest D16 between a four-byte host depth aspect and two-byte color or D16 depth.
	const bool source_wide = DepthStencilTransferBytes(source.backing.format) == sizeof(uint32_t);
	if (source_wide ==
	    (DepthStencilTransferBytes(destination.backing.format) == sizeof(uint32_t))) {
		return false;
	}
	auto& depth  = source_wide ? source : destination;
	auto& narrow = source_wide ? destination : source;
	if (depth.info.bytes_per_block != sizeof(uint16_t) ||
	    narrow.info.bytes_per_block != sizeof(uint16_t)) {
		return false;
	}
	EXIT_IF(source.backing.samples != 1 || destination.backing.samples != 1 ||
	        source.info.resources.levels != 1 || destination.info.resources.levels != 1 ||
	        source.info.extent != destination.info.extent ||
	        source.info.resources.layers != destination.info.resources.layers);

	const auto     layers = depth.info.resources.layers;
	const uint64_t depth_slice =
	    static_cast<uint64_t>(depth.info.pitch) * depth.info.extent.height * sizeof(uint32_t);
	const uint64_t narrow_slice =
	    static_cast<uint64_t>(narrow.info.pitch) * narrow.info.extent.height * sizeof(uint16_t);
	EXIT_IF(layers == 0 || depth_slice > UINT64_MAX / layers || narrow_slice > UINT64_MAX / layers);
	const std::array depth_copies {
	    vk::BufferImageCopy {0,
	                         depth.info.pitch,
	                         depth.info.extent.height,
	                         {vk::ImageAspectFlagBits::eDepth, 0, 0, layers},
	                         {},
	                         depth.info.extent}};
	const std::array narrow_copies {
	    vk::BufferImageCopy {0,
	                         narrow.info.pitch,
	                         narrow.info.extent.height,
	                         {narrow.info.IsDepth() ? vk::ImageAspectFlagBits::eDepth
	                                                : vk::ImageAspectFlagBits::eColor,
	                          0, 0, layers},
	                         {},
	                         narrow.info.extent}};

	auto depth_buffer  = m_tiler.GetScratchBuffer(depth_slice * layers);
	auto narrow_buffer = m_tiler.GetScratchBuffer(narrow_slice * layers, depth_buffer.buffer);
	const TileManager::D16Layout promote_layout {
	    .width               = depth.info.extent.width,
	    .height              = depth.info.extent.height,
	    .layers              = layers,
	    .source_row_stride   = static_cast<uint64_t>(narrow.info.pitch) * sizeof(uint16_t),
	    .target_row_stride   = static_cast<uint64_t>(depth.info.pitch) * sizeof(uint32_t),
	    .source_slice_stride = narrow_slice,
	    .target_slice_stride = depth_slice,
	};
	const bool d32 = DepthAspectTransferFormat(depth.backing.format) == vk::Format::eD32Sfloat;
	if (source_wide) {
		source.Download(depth_copies, depth_buffer.buffer, depth_buffer.offset, depth_buffer.size);
		m_tiler.ConvertD16(depth_buffer, narrow_buffer, TileManager::D16Direction::Demote, d32,
		                   {.width               = promote_layout.width,
		                    .height              = promote_layout.height,
		                    .layers              = promote_layout.layers,
		                    .source_row_stride   = promote_layout.target_row_stride,
		                    .target_row_stride   = promote_layout.source_row_stride,
		                    .source_slice_stride = promote_layout.target_slice_stride,
		                    .target_slice_stride = promote_layout.source_slice_stride});
		destination.Upload(narrow_copies, narrow_buffer.buffer, narrow_buffer.offset,
		                   narrow_buffer.size);
	} else {
		source.Download(narrow_copies, narrow_buffer.buffer, narrow_buffer.offset,
		                narrow_buffer.size);
		m_tiler.ConvertD16(narrow_buffer, depth_buffer, TileManager::D16Direction::Promote, d32,
		                   promote_layout);
		destination.Upload(depth_copies, depth_buffer.buffer, depth_buffer.offset,
		                   depth_buffer.size);
	}
	return true;
}

// maintenance8 allows bitwise copies between these color formats and a depth or stencil aspect.
static bool CanCopyAspectToColor(vk::Format depth, vk::Format color) {
	switch (DepthStencilTransferBytes(depth)) {
		case 1:
			return color == vk::Format::eR8Uint || color == vk::Format::eR8Sint ||
			       color == vk::Format::eR8Unorm || color == vk::Format::eR8Snorm;
		case 2:
			return color == vk::Format::eR16Uint || color == vk::Format::eR16Sint ||
			       color == vk::Format::eR16Unorm || color == vk::Format::eR16Snorm ||
			       color == vk::Format::eR16Sfloat;
		case 4:
			return color == vk::Format::eR32Uint || color == vk::Format::eR32Sint ||
			       color == vk::Format::eR32Sfloat;
		default: return false;
	}
}

void TextureCache::CopyImage(ImageId destination_id, ImageId source_id) {
	RefreshCopySource(source_id);
	auto& destination = m_slot_images[destination_id];
	auto& source      = m_slot_images[source_id];
	TrackImage(destination_id);
	destination.refresh_note.hash_valid      = false;
	destination.refresh_note.native_is_guest = false;
	if (source.backing.samples != destination.backing.samples) {
		EXIT("TextureCache: cannot issue an unequal-sample image copy\n");
	}
	destination.RefreshComplete();
	if (source.IsBufferModified()) {
		if (source.info.data == destination.info.data) {
			if (RefreshProf::Enabled()) [[unlikely]] {
				RefreshProf::NoteDirty(destination, RefreshProf::ImageCopy, destination.info.data.address,
				                       destination.info.data.size);
			}
			destination.MarkBufferModified();
		}
		return;
	}
	const bool source_depth = source.info.IsDepth();
	const bool dest_depth   = destination.info.IsDepth();
	const bool direct_copy =
	    source.info.GetColorTransform() == destination.info.GetColorTransform() &&
	    (source.backing.format == destination.backing.format ||
	     (!source_depth && !dest_depth &&
	      vk::blockSize(source.backing.format) == vk::blockSize(destination.backing.format)) ||
	     (m_graphics.maintenance8_enabled && source_depth != dest_depth &&
	      source.backing.image_type == destination.backing.image_type &&
	      CanCopyAspectToColor(source_depth ? source.backing.format : destination.backing.format,
	                           source_depth ? destination.backing.format : source.backing.format)));
	if (direct_copy) {
		destination.CopyImage(source);
	} else if (!CopyD16(destination, source)) {
		if (source.backing.samples != 1 || destination.backing.samples != 1) {
			EXIT("TextureCache: cross-format multisample image copy is unsupported\n");
		}
		auto& copy_buffer = m_buffer_cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
		destination.CopyImageWithBuffer(source, copy_buffer, m_tiler);
	}
	if (source.IsGpuModified()) {
		const bool was_gpu_modified = destination.IsGpuModified();
		DropGuestSiblings(destination);
		destination.MarkGpuModified(StampGpuWrites());
		if (OverlapWriteOrder()) {
			// The copied bytes are as old as the source's write, not the copy.
			destination.gpu_write_seq = source.gpu_write_seq;
			const auto levels = std::min(source.backing.mip_levels, destination.backing.mip_levels);
			for (uint32_t level = 0; level < destination.level_write_seq.size(); ++level) {
				if (level < levels) {
					destination.level_write_seq[level] = source.level_write_seq[level];
				} else if (!was_gpu_modified) {
					destination.level_write_seq[level] = 0;
				}
			}
		}
	}
	destination.ClearBufferModified();
}

void TextureCache::CopyImageThroughBuffer(ImageId destination_id, ImageId source_id) {
	auto& destination = m_slot_images[destination_id];
	auto& source      = m_slot_images[source_id];
	destination.CopyImageWithBuffer(source, m_buffer_cache.GetUtilityBuffer(MemoryUsage::DeviceLocal),
	                                m_tiler);
}

void TextureCache::CopyStencil(ImageId destination_id, ImageId source_id) {
	auto&      source            = m_slot_images[source_id];
	const auto source_stencil_id = FindStencilPlane(source, source.info.stencil);
	// Without a bound stencil plane, guest memory is current.
	if (!source_stencil_id) {
		return;
	}
	RefreshImage(source_stencil_id);
	auto& destination = m_slot_images[destination_id];
	// A destination with a larger plane at the same address gets its whole own plane.
	const bool same_plane            = destination.info.stencil == source.info.stencil;
	destination.stencil_subresources = same_plane ? source.stencil_subresources
	                                              : ImageSubresourceRange {0, destination.info.resources.levels, 0,
	                                                                       destination.info.resources.layers};
	const auto stencil_id =
	    AssociateStencil(destination_id, same_plane ? source.info.stencil : destination.info.stencil);
	if (!same_plane) {
		static std::atomic<uint32_t> s_resized {0};
		if (const auto n = s_resized.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
			std::printf("Note: stencil carried to a replacement plane of another size (%u so far)\n", n);
		}
	}
	// The copy covers only the source extent; the rest comes from guest memory.
	RefreshImage(stencil_id);
	destination.CopyImage(source, true);
	if (m_slot_images[source_stencil_id].IsGpuModified()) {
		TrackImage(stencil_id);
		CommitGpuWrite(m_slot_images[stencil_id]);
	}
}

void TextureCache::CopyImageMip(ImageId destination_id, ImageId source_id, uint32_t mip,
                                uint32_t layer) {
	RefreshCopySource(source_id);
	if (m_slot_images[destination_id].IsBufferModified()) {
		RefreshImage(destination_id);
	}
	auto& destination = m_slot_images[destination_id];
	auto& source      = m_slot_images[source_id];
	TrackImage(destination_id);
	destination.refresh_note.hash_valid      = false;
	destination.refresh_note.native_is_guest = false;
	if (source.IsBufferModified() || source.backing.samples != destination.backing.samples) {
		EXIT("TextureCache: invalid mip-copy ownership or sample count\n");
	}
	destination.CopyMip(source, mip, layer,
	                    m_buffer_cache.GetUtilityBuffer(MemoryUsage::DeviceLocal));
	if (source.IsGpuModified()) {
		const auto older = destination.IsGpuModified() ? destination.gpu_write_seq : UINT64_MAX;
		DropGuestSiblings(destination);
		destination.MarkGpuModified(StampGpuWrites());
		if (OverlapWriteOrder()) {
			// The image now mixes two writes; it counts as old as the older one.
			destination.gpu_write_seq = std::min(older, source.gpu_write_seq);
			// One layer of `mip` now holds the source's level 0; levels still holding guest bytes stay 0.
			const auto mip_order = destination.level_write_seq[mip];
			destination.StampLevels(older != UINT64_MAX, 0, 0, true);
			destination.level_write_seq[mip] =
			    older != UINT64_MAX ? std::min(mip_order, source.level_write_seq[0]) : 0;
		}
	}
}

// The case where the old lexicographic {levels, layers} order took cached as covering requested
// and containment does not: more levels, fewer layers.
static bool OnlyLexicographicCover(const ImageSubresources& cached, const ImageSubresources& requested) {
	return !cached.Contains(requested) && cached.levels > requested.levels;
}

// A cache decision that containment changed: one console line at each power of two.
static void NoteContainmentDecision() {
	static std::atomic<uint32_t> s_changed {0};
	if (const auto n = s_changed.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
		std::printf("Note: cached image with more levels but fewer layers no longer reused (%u so far)\n", n);
	}
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested, BindingType binding,
                                          ImageId cached_id, bool& keep_both) {
	const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site, binding == BindingType::Storage        ? RefreshProf::DropOverlapStorage
	                                                                      : binding == BindingType::RenderTarget ? RefreshProf::DropOverlapTarget
	                                                                      : binding == BindingType::DepthTarget  ? RefreshProf::DropOverlapDepth
	                                                                                                             : RefreshProf::DropOverlapOther);
	auto& cached = m_slot_images[cached_id];
	if ((!cached.info.IsDepth() && !requested.IsDepth()) ||
	    cached.info.tile_mode != requested.tile_mode) {
		return {};
	}
	const bool stencil_match = requested.HasStencil() == cached.info.HasStencil();
	const bool bpp_match     = requested.bytes_per_block == cached.info.bytes_per_block;
	// PPSA04264, PPSA04288
	// A depth or storage view can cover a prefix of the same array. HTile describes the
	// depth view separately from the texel layout preserved in either direction.
	const bool retain_cached_layout =
	    requested.samples == 1 && cached.info.samples == 1 && cached.backing.samples == 1 &&
	    requested.data.size < cached.info.data.size && requested.extent == cached.info.extent &&
	    requested.resources.levels == 1 && cached.info.resources.levels == 1 &&
	    requested.resources.layers != 0 &&
	    requested.resources.layers < cached.info.resources.layers &&
	    requested.type == cached.info.type && requested.pitch == cached.info.pitch &&
	    requested.mip_layout[0].offset == 0 &&
	    cached.info.mip_layout[0].offset == 0 &&
	    requested.mip_layout[0].size == requested.data.size &&
	    cached.info.mip_layout[0].size == cached.info.data.size &&
	    requested.data.size % requested.resources.layers == 0 &&
	    cached.info.data.size % cached.info.resources.layers == 0 &&
	    requested.data.size / requested.resources.layers ==
	        cached.info.data.size / cached.info.resources.layers &&
	    !requested.HasStencil() && !cached.info.HasStencil() &&
	    (requested.metadata.kind == ImageMetadataKind::None ||
	     requested.metadata.kind == ImageMetadataKind::Htile) &&
	    (cached.info.metadata.kind == ImageMetadataKind::None ||
	     cached.info.metadata.kind == ImageMetadataKind::Htile);
	// Depth bytes sampled through a color format no depth view provides (16_UINT, 8_8_UNORM)
	// need a color copy of the whole single-sample depth layout.
	const bool raw_depth_texture =
	    cached.info.IsDepth() && !requested.IsDepth() && !cached.info.HasSeparateStencil() &&
	    !requested.HasMetadata() && cached.backing.samples == 1 && requested.samples == 1 &&
	    requested.pitch == cached.info.pitch &&
	    (requested.resources == cached.info.resources || retain_cached_layout) &&
	    !IsSupportedSampledDepthFormat(cached.info.pixel_format, requested.pixel_format);
	// A padded pitch lets a larger depth target match a smaller one at the same address.
	const bool grown_depth_target = binding == BindingType::DepthTarget &&
	                                (requested.extent.width > cached.info.extent.width ||
	                                 requested.extent.height > cached.info.extent.height);
	const bool lexicographic_cover = OnlyLexicographicCover(cached.info.resources, requested.resources);
	bool       recreate = (!cached.info.resources.Contains(requested.resources) && !lexicographic_cover) ||
	                requested.IsVolume() != cached.info.IsVolume();
	switch (binding) {
		case BindingType::Texture:
			recreate |= requested.IsDepth() && !cached.info.IsDepth();
			recreate |= raw_depth_texture;
			break;
		case BindingType::Storage: recreate |= cached.info.IsDepth(); break;
		case BindingType::RenderTarget: recreate |= cached.info.IsDepth(); break;
		case BindingType::DepthTarget:
			recreate |= !cached.info.IsDepth();
			recreate |= cached.info.IsDepth() && !(stencil_match && bpp_match);
			// The render area follows the requested extent, so the attachment must cover it.
			recreate |= grown_depth_target;
			break;
		case BindingType::VideoOut: recreate |= cached.info.IsDepth(); break;
	}
	if (!recreate && lexicographic_cover) {
		NoteContainmentDecision();
		recreate = true;
	}
	if (!recreate) {
		return cached_id;
	}
	if (KeepBeside(cached, requested, binding)) {
		keep_both = true;
		return {};
	}
	RefreshImage(cached_id);
	auto info = requested;
	if (retain_cached_layout) {
		info.data               = cached.info.data;
		info.resources          = cached.info.resources;
		info.mip_layout         = cached.info.mip_layout;
		info.tiling             = cached.info.tiling;
		info.tiled_slice_stride = cached.info.tiled_slice_stride;
		info.first_tail_level   = cached.info.first_tail_level;
	}
	info.htile_initial_clear  = false;
	const auto replacement_id = InsertImage(info);
	auto&      replacement    = m_slot_images[replacement_id];
	replacement.usage         = cached.usage;
	if (cached.binding.is_bound || cached.binding.is_target) {
		cached.binding.needs_rebind = true;
	}
	// The depth surface last bound with an HTile range holds its pending clears. A texel alias has
	// no HTile and may write only some tiles before the next depth bind, so a single-subresource
	// owner first applies the clear that bind would load. Array clears may be stale or outside the
	// HTile.
	const auto metadata  = m_surface_metas.find(cached.info.metadata.range.address);
	const bool owns_meta = metadata != m_surface_metas.end() &&
	                       metadata->second.depth_address == cached.info.data.address;
	if (owns_meta && metadata->second.clear_mask.test(0) && !info.IsDepth() &&
	    cached.info.resources == ImageSubresources {} &&
	    (ImageAspectMask(cached.backing.format) & vk::ImageAspectFlagBits::eDepth)) {
		vk::ClearValue clear {};
		clear.depthStencil.depth = HostDepthClear(
		    cached.backing.format,
		    std::bit_cast<float>(static_cast<uint32_t>(cached.info.metadata.clear_word)));
		ClearImage(m_scheduler.Current(), cached_id, cached.backing.format,
		           {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}, clear);
	}
	if (RetireThroughGuestMemory(replacement_id, cached_id)) {
		return replacement_id;
	}
	// The copy below covers only the cached layers and levels; the rest start from guest memory.
	if (info.resources.levels > cached.info.resources.levels ||
	    info.resources.layers > cached.info.resources.layers) {
		InitializeImage(replacement_id);
	}
	if (cached.backing.samples == replacement.backing.samples) {
		const bool copy_supported =
		    cached.backing.samples == 1 || cached.backing.format == replacement.backing.format ||
		    (!cached.info.IsDepth() && !replacement.info.IsDepth() &&
		     ImageViewOps::FormatsCompatible(cached.backing.format, replacement.backing.format));
		if (copy_supported) {
			if (grown_depth_target) {
				// The copy covers only the cached extent and marks the replacement current, so
				// upload the rest from guest memory first.
				RefreshImage(replacement_id);
			}
			CopyImage(replacement_id, cached_id);
			// Draws write stencil into the depth image only; it is lost when the image is freed.
			if (binding == BindingType::DepthTarget && cached.info.IsDepth() &&
			    cached.info.HasStencil() && requested.HasStencil() &&
			    requested.stencil.address == cached.info.stencil.address &&
			    cached.backing.format == replacement.backing.format) {
				CopyStencil(replacement_id, cached_id);
			}
		} else {
			LOGF_COLOR(Log::Color::BrightYellow,
			           "TextureCache: unsupported cross-format multisample depth copy\n");
		}
	} else if (cached.backing.samples == 1 && replacement.backing.samples > 1 &&
	           replacement.info.IsDepth()) {
		RefreshCopySource(cached_id);
		if (cached.IsBufferModified() || cached.IsDefinitelyCpuDirty()) {
			EXIT("TextureCache: multisample depth conversion source is not native-current\n");
		}
		m_blit_helper.ReinterpretColorAsMsDepth(cached, replacement);
		CommitGpuWrite(replacement);
	} else {
		LOGF_COLOR(Log::Color::BrightYellow,
		           "TextureCache: unsupported unequal-sample depth overlap copy (%u -> %u)\n",
		           cached.backing.samples, replacement.backing.samples);
	}
	FreeImage(cached_id);
	return replacement_id;
}

namespace BcAlias {

bool Matches(const ImageInfo& requested, const ImageInfo& cached) {
	return requested.guest_format != cached.guest_format &&
	       requested.IsBlock() != cached.IsBlock() &&
	       requested.tile_mode == cached.tile_mode &&
	       requested.bytes_per_block == cached.bytes_per_block &&
	       requested.samples == 1 && cached.samples == 1 &&
	       (requested.data != cached.data || requested.resources != cached.resources ||
	        requested.BlockExtent() != cached.BlockExtent()) &&
	       !TextureCache::SameBacking(cached, requested, false);
}

bool Publish(TextureCache& cache, Image& image) {
	if (!cache.CanDownload(image)) {
		return false;
	}
	// ObtainBuffer preserves padding and records ownership before the GPU-only transfer.
	auto [buffer, offset] =
	    cache.m_buffer_cache.ObtainBuffer(image.info.data.address, image.info.data.size, true);
	cache.DownloadImage(image, *buffer, offset, image.info.data.size, image.info.resources.levels);
	image.ClearGpuModified();
	if (RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::NoteDirty(image, RefreshProf::BcAlias, image.info.data.address, image.info.data.size);
	}
	image.MarkBufferModified();
	return true;
}

// Every level of `merged` under `cached`'s bytes was written whole after `cached` was: a later write
// to another level of `merged` does not make its old bytes there newer.
bool NewerOver(const Image& merged, const Image& cached) {
	if (!merged.Overlaps(cached.info.data.address, cached.info.data.size)) {
		return false;
	}
	const auto base  = merged.info.data.address;
	const auto begin = std::max(base, cached.info.data.address) - base;
	const auto end   = std::min(merged.info.data.End(), cached.info.data.End()) - base;
	bool       under = false;
	for (uint32_t level = 0; level < std::min<size_t>(merged.info.resources.levels, merged.level_write_seq.size());
	     ++level) {
		const auto& mip = merged.info.mip_layout[level];
		if (mip.offset < end && begin < mip.offset + mip.size) {
			if (merged.level_write_seq[level] <= cached.gpu_write_seq) {
				return false;
			}
			under = true;
		}
	}
	return under;
}

void Resolve(TextureCache& cache, ImageId cached_id, ImageId merged_id) {
	auto& cached = cache.m_slot_images[cached_id];
	auto* merged = merged_id ? &cache.m_slot_images[merged_id] : nullptr;
	cache.MarkDirtyIfEdgesModified(cached);
	// PS5 raw block images can span several packed BC mips. Transfer their complete
	// guest bytes, including tail padding, before retiring the incompatible backing.
	if (cached.SafeToDownload()) {
		const bool merged_safe = merged != nullptr && merged->SafeToDownload();
		// A cached image left inside a range the merged image wrote later holds stale bytes: those
		// must not land over the newer ones (KYTY_TEXCACHE_OVERLAP_INVALIDATE).
		const bool merged_last = merged_safe && OverlapWriteOrder() && NewerOver(*merged, cached);
		if (merged_last ? !cache.CanDownload(*merged)
		                : merged_safe && !Publish(cache, *merged)) {
			return;
		}
		if (!Publish(cache, cached)) {
			return;
		}
		if (merged_last) {
			(void)Publish(cache, *merged);
			static std::atomic<uint64_t> reordered {0};
			const auto n = reordered.fetch_add(1, std::memory_order_relaxed) + 1;
			if ((n & (n - 1)) == 0) {
				LOGF("TextureCache: KYTY_TEXCACHE_OVERLAP_INVALIDATE: %" PRIu64
				     " newer images published after an older raw/BC alias\n",
				     n);
			}
		}
		if (merged) {
			if (RefreshProf::Enabled()) [[unlikely]] {
				RefreshProf::NoteDirty(*merged, RefreshProf::BcAlias, merged->info.data.address,
				                       merged->info.data.size);
			}
			merged->MarkBufferModified();
		}
	}
	cached.binding.needs_rebind |= cached.binding.is_bound || cached.binding.is_target;
	cache.FreeImage(cached_id);
}

} // namespace BcAlias

TextureCache::OverlapResult TextureCache::ResolveOverlap(const ImageInfo& requested,
                                                         BindingType binding, ImageId cached_id,
                                                         ImageId merged_id, bool exact_format,
                                                         bool heap) {
	auto& cached = m_slot_images[cached_id];
	if (!cached.registered) {
		return {merged_id};
	}
	// PS5: image heaps keep BC images and raw block views of their layers resident together, so a
	// raw read of a layer subset with the same levels views the BC image instead of evicting it.
	const bool raw_view = binding == BindingType::Texture && !requested.IsBlock() &&
	                      requested.type == cached.info.type &&
	                      requested.data.address == cached.info.data.address &&
	                      requested.BlockExtent() == cached.info.BlockExtent() &&
	                      requested.resources.levels == cached.info.resources.levels &&
	                      requested.resources.layers < cached.info.resources.layers;
	if (!raw_view && BcAlias::Matches(requested, cached.info) && !cached.IsCpuDirty()) {
		BcAlias::Resolve(*this, cached_id, merged_id);
		return {merged_id};
	}
	const bool safe_to_delete = m_gc_tick - cached.tick_accessed_last > NumFramesBeforeRemoval &&
	                            cached.heap_refs.load(std::memory_order_relaxed) == 0u;

	const uint32_t requested_block = requested.bytes_per_block * requested.samples;
	const uint32_t cached_block    = cached.info.bytes_per_block * cached.info.samples;
	if (requested.data.address == cached.info.data.address &&
	    requested.BlockExtent() == cached.info.BlockExtent() && requested_block == cached_block) {
		bool keep_both = false;
		if (const auto depth_id = ResolveDepthOverlap(requested, binding, cached_id, keep_both)) {
			return {depth_id};
		}
		if (keep_both) {
			return {merged_id};
		}
		// Compare the levels both layouts store. A new texture at a recycled address can
		// have the same extent and pitch but place mip zero after a different mip tail.
		const auto shared_levels =
		    std::min(requested.resources.levels, cached.info.resources.levels);
		const bool guest_texture = binding == BindingType::Texture &&
		                           (!cached.IsGpuModified() || cached.IsDefinitelyCpuDirty() ||
		                            cached.IsBufferModified());
		const bool compare_mips =
		    requested.resources == cached.info.resources ||
		    (guest_texture && requested.resources.levels != cached.info.resources.levels);
		if (requested.tile_mode != cached.info.tile_mode ||
		    (compare_mips && !std::equal(requested.mip_layout.begin(),
		                                 requested.mip_layout.begin() + shared_levels,
		                                 cached.info.mip_layout.begin()))) {
			if (safe_to_delete) {
				FreeImage(cached_id);
			}
			return {merged_id};
		}
		if (requested.GetColorTransform() != cached.info.GetColorTransform()) {
			return {ExpandImage(requested, cached_id)};
		}
		if (requested.IsBlock() && !cached.info.IsBlock()) {
			return {ExpandImage(requested, cached_id)};
		}
		// Volume depth is not an array-layer count. A larger depth, or a larger width
		// within the same pitch, can retain the same block-slice layout while requiring
		// a larger native image.
		const bool volume_contains_cached = requested.type == cached.info.type &&
		                                    requested.resources == cached.info.resources &&
		                                    requested.extent.width >= cached.info.extent.width &&
		                                    requested.extent.height >= cached.info.extent.height &&
		                                    requested.extent.depth >= cached.info.extent.depth;
		if ((requested.IsVolume() || cached.info.IsVolume()) &&
		    (requested.data.size == cached.info.data.size ||
		     (volume_contains_cached && requested.data.size > cached.info.data.size))) {
			if (KeepBeside(cached, requested, binding)) {
				return {merged_id};
			}
			return {ExpandImage(requested, cached_id)};
		}
		// PPSA08394
		// A view cannot change the native image type or grow its extent.
		const bool compatible_format =
		    ImageViewOps::FormatsCompatible(cached.info.pixel_format, requested.pixel_format);
		if (requested.data.size == cached.info.data.size &&
		    requested.resources == cached.info.resources && compatible_format &&
		    (requested.type != cached.info.type
		         ? requested.extent == cached.info.extent
		         : requested.extent.width > cached.info.extent.width &&
		               requested.extent.height >= cached.info.extent.height &&
		               requested.extent.depth >= cached.info.extent.depth)) {
			return {ExpandImage(requested, cached_id)};
		}
		// Raw face writes can precede the first view of the full floating-point cube.
		const bool compatible_array = !exact_format && compatible_format && !cached.info.IsBlock() &&
		                              requested.extent == cached.info.extent &&
		                              requested.resources.levels == cached.info.resources.levels;
		// PS5 mip tails can expose more levels without increasing the guest allocation.
		if ((requested.pixel_format == cached.info.pixel_format || compatible_array) &&
		    requested.type == cached.info.type &&
		    !cached.info.resources.Contains(requested.resources) &&
		    (requested.data.size > cached.info.data.size ||
		     (requested.data.size == cached.info.data.size &&
		      requested.extent == cached.info.extent &&
		      cached.info.resources.levels > 1 &&
		      requested.resources.layers == cached.info.resources.layers))) {
			if (OnlyLexicographicCover(cached.info.resources, requested.resources)) {
				NoteContainmentDecision();
			}
			return {ExpandImage(requested, cached_id)};
		}
		if (requested.type != cached.info.type) {
			return {merged_id};
		}
		// A raw block view of a BC image (or the reverse) has the same block extent: same image.
		// A larger volume of the same format beside guest-only contents stays a separate image below.
		const bool reshaped_guest_volume =
		    requested.IsVolume() && cached.info.IsVolume() && !cached.IsGpuModified() &&
		    requested.pixel_format == cached.info.pixel_format &&
		    requested.data.size > cached.info.data.size;
		const bool other_extent =
		    requested.extent != cached.info.extent && requested.IsBlock() == cached.info.IsBlock() &&
		    compatible_format && requested.resources == cached.info.resources &&
		    !reshaped_guest_volume &&
		    (requested.IsVolume() || requested.data.size == cached.info.data.size);
		const bool shared_image = heap || cached.heap_refs.load(std::memory_order_relaxed) != 0u ||
		                          cached.binding.is_bound || cached.binding.is_target;
		const bool maybe_stale  = cached.IsGpuModified() && cached.IsMaybeCpuDirty();
		if (!merged_id && other_extent && !shared_image && !maybe_stale &&
		    (binding == BindingType::Texture || binding == BindingType::Storage) &&
		    CanDownload(cached)) {
			BcAlias::Resolve(*this, cached_id, {});
			// One console line at each power of two.
			static std::atomic<uint32_t> s_own_extent {0};
			if (const auto n = s_own_extent.fetch_add(1, std::memory_order_relaxed) + 1;
			    std::has_single_bit(n)) {
				std::printf("Note: texture at a cached image of another extent got its own image (%u so far)\n",
				            n);
			}
			return {};
		}
		if (requested.pixel_format != cached.info.pixel_format ||
		    requested.data.size <= cached.info.data.size) {
			const auto result_id = merged_id ? merged_id : cached_id;
			return {ImageViewOps::FormatsCompatible(m_slot_images[result_id].info.pixel_format,
			                                        requested.pixel_format)
			            ? result_id
			            : ImageId {}};
		}
		// A volume allocation reused for a differently shaped volume. Neither extent
		// contains the other, so the requested volume is a separate guest image.
		if (requested.IsVolume() && cached.info.IsVolume()) {
			if (safe_to_delete) {
				FreeImage(cached_id);
			}
			return {merged_id};
		}
		EXIT("TextureCache: unresolvable equal-address image overlap, address=0x%016" PRIx64
		     " requested=%ux%u "
		     "cached=%ux%u requested_size=0x%016" PRIx64 " cached_size=0x%016" PRIx64
		     " type=%u/%u tile=%u/%u extent=%ux%ux%u/%ux%ux%u pitch=%u/%u format=%u/%u"
		     " guest_format=%u/%u samples=%u/%u\n",
		     requested.data.address, requested.resources.levels, requested.resources.layers,
		     cached.info.resources.levels, cached.info.resources.layers, requested.data.size,
		     cached.info.data.size, static_cast<uint32_t>(requested.type),
		     static_cast<uint32_t>(cached.info.type), static_cast<uint32_t>(requested.tile_mode),
		     static_cast<uint32_t>(cached.info.tile_mode), requested.extent.width,
		     requested.extent.height, requested.extent.depth, cached.info.extent.width,
		     cached.info.extent.height, cached.info.extent.depth, requested.pitch,
		     cached.info.pitch, static_cast<uint32_t>(requested.pixel_format),
		     static_cast<uint32_t>(cached.info.pixel_format),
		     static_cast<uint32_t>(requested.guest_format),
		     static_cast<uint32_t>(cached.info.guest_format), requested.samples,
		     cached.info.samples);
	}

	if (const auto view = requested.SubresourceOf(cached.info); view.mip >= 0) {
		return {cached_id, view.mip, view.layer};
	}

	if (const auto view = cached.info.SubresourceOf(requested); view.mip >= 0) {
		if (!merged_id) {
			return {ExpandImage(requested, cached_id)};
		}
		cached.binding.needs_rebind |= cached.binding.is_bound || cached.binding.is_target;
		m_slot_images[merged_id].binding.is_target |= cached.binding.is_target;
		CopyImageMip(merged_id, cached_id, static_cast<uint32_t>(view.mip),
		             static_cast<uint32_t>(view.layer));
		FreeImage(cached_id);
		return {merged_id};
	}
	if (requested.data.address >= cached.info.data.address && safe_to_delete) {
		FreeImage(cached_id);
	}
	return {merged_id};
}

// The layers [0, L) of the expanded image that the copy from source fills whole, so its upload
// can skip them; 0 unless source is exactly those layers.
static uint32_t CopiedLayers(const Image& source, const Image& expanded) {
	const auto& cached = source.info;
	const auto& info   = expanded.info;
	const auto  layers = cached.resources.layers;
	if (source.depth_id || source.IsBufferModified() || info.IsDepth() ||
	    cached.type != info.type || !cached.IsCompatible(info) ||
	    source.backing.format != expanded.backing.format ||
	    source.backing.mip_levels != expanded.backing.mip_levels || cached.extent != info.extent ||
	    cached.pitch != info.pitch || cached.tile_mode != info.tile_mode ||
	    cached.resources.levels != info.resources.levels || layers >= info.resources.layers) {
		return 0;
	}
	const auto kept = info.Layers(0, layers);
	return kept && kept->data == cached.data &&
	               kept->tiled_slice_stride == cached.tiled_slice_stride &&
	               kept->first_tail_level == cached.first_tail_level &&
	               std::equal(cached.mip_layout.begin(),
	                          cached.mip_layout.begin() + cached.resources.levels,
	                          kept->mip_layout.begin())
	           ? layers
	           : 0;
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId source_id) {
	RefreshCopySource(source_id);
	const auto expanded_id = InsertImage(info);
	auto&      source      = m_slot_images[source_id];
	if (source.binding.is_bound || source.binding.is_target) {
		source.binding.needs_rebind = true;
	}
	if (RetireThroughGuestMemory(expanded_id, source_id)) {
		return expanded_id;
	}
	InitializeImage(expanded_id, CopiedLayers(source, m_slot_images[expanded_id]));
	if (const auto view = source.info.SubresourceOf(info); view.mip >= 0) {
		CopyImageMip(expanded_id, source_id, static_cast<uint32_t>(view.mip),
		             static_cast<uint32_t>(view.layer));
	} else {
		CopyImage(expanded_id, source_id);
	}
	FreeImage(source_id);
	return expanded_id;
}

bool TextureCache::RetireThroughGuestMemory(ImageId replacement_id, ImageId retired_id) {
	const auto& replacement = m_slot_images[replacement_id].info;
	auto&       retired     = m_slot_images[retired_id];
	// Whatever replaces a depth image (even a color image), its GPU-written stencil is kept.
	PublishStencil(retired);
	if (replacement.resources.Contains(retired.info.resources)) {
		return false;
	}
	if (replacement.type != retired.info.type || replacement.IsDepth() != retired.info.IsDepth() ||
	    replacement.samples != 1 ||
	    replacement.metadata.compression != VideoOutCompression::Uncompressed ||
	    (retired.IsGpuModified() && !retired.SafeToDownload()) || HasGpuModifiedStencil(retired) ||
	    (retired.IsGpuModified() && !BcAlias::Publish(*this, retired))) {
		return false;
	}
	InitializeImage(replacement_id);
	FreeImage(retired_id);
	static std::atomic<uint32_t> s_retired {0};
	if (const auto n = s_retired.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
		std::printf("Note: replaced image retired through guest memory (%u so far)\n", n);
	}
	return true;
}

void TextureCache::PublishStencil(const Image& depth) {
	for (const auto id: depth.stencil_ids) {
		auto& plane = m_slot_images[id];
		if (!plane.IsGpuModified() || !CanDownloadStencil(plane)) {
			continue;
		}
		RefreshImage(id);
		auto [buffer, offset] =
		    m_buffer_cache.ObtainBuffer(plane.info.data.address, plane.info.data.size, true);
		DownloadStencil(plane, *buffer, offset);
		plane.ClearGpuModified();
		plane.MarkBufferModified();
		static std::atomic<uint32_t> s_published {0};
		if (const auto n = s_published.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
			std::printf("Note: GPU-written stencil written back before its depth image was replaced (%u so far)\n",
			            n);
		}
	}
}

bool TextureCache::HasGpuModifiedStencil(const Image& depth) const {
	return std::ranges::any_of(depth.stencil_ids,
	                           [this](ImageId id) { return m_slot_images[id].IsGpuModified(); });
}

bool TextureCache::CanDownload(const Image& image, bool dcc_as_plain) const {
	const auto& info = image.info;
	if (info.samples != 1 || image.backing.samples != 1 || info.resources.layers == 0 ||
	    info.data.size % info.resources.layers != 0) {
		return false;
	}
	if (UploadBinding(image) == BindingType::DepthTarget) {
		return IsSupportedDepthPlaneReadback(info) &&
		       Prospero::NumBytesPerElement(info.guest_format) == info.bytes_per_block;
	}
	return (dcc_as_plain || info.metadata.compression == VideoOutCompression::Uncompressed) &&
	       (!info.IsTiled() || !Prospero::IsFmaskTextureFormat(info.guest_format)) &&
	       info.LinearSize() != 0;
}

void TextureCache::UploadImage(Image& image, const ImageInfo& range, uint32_t first_layer,
                               Buffer& source, uint64_t source_offset) {
	auto& destination = image.depth_id ? m_slot_images[image.depth_id] : image;
	const auto& info        = image.info;
	const auto  binding     = image.depth_id ? BindingType::DepthTarget : UploadBinding(image);
	if (binding != BindingType::DepthTarget) {
		if ((binding == BindingType::RenderTarget || binding == BindingType::VideoOut) &&
		    (info.resources.layers == 0 || info.data.size % info.resources.layers != 0 ||
		     image.backing.samples != 1)) {
			EXIT("TextureCache: invalid color-attachment upload\n");
		}
		const auto linear = m_tiler.Detile(source.Handle(), source_offset, range, first_layer);
		auto       copies = range.BufferCopies(linear.offset);
		for (auto& copy: copies) {
			copy.imageSubresource.baseArrayLayer += first_layer;
		}
		destination.Upload(copies, linear.buffer, linear.offset, linear.size);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureUploadBytes, linear.size);
		return;
	}

	if (first_layer != 0 || destination.backing.samples != 1 || info.resources.layers == 0 ||
	    info.data.size % info.resources.layers != 0 ||
	    Prospero::NumBytesPerElement(info.guest_format) != info.bytes_per_block) {
		EXIT("TextureCache: invalid depth upload: stencil=%u addr=0x%016" PRIx64
		     " size=0x%016" PRIx64
		     " format=%u elem_bytes=%u bytes_per_block=%u tile=%u extent=%ux%ux%u pitch=%u "
		     "levels=%u layers=%u samples=%u backing_samples=%u\n",
		     image.depth_id ? 1u : 0u, info.data.address, info.data.size,
		     static_cast<uint32_t>(info.guest_format),
		     static_cast<uint32_t>(Prospero::NumBytesPerElement(info.guest_format)),
		     static_cast<uint32_t>(info.bytes_per_block), static_cast<uint32_t>(info.tile_mode),
		     info.extent.width, info.extent.height, info.extent.depth, info.pitch,
		     info.resources.levels, info.resources.layers, info.samples,
		     destination.backing.samples);
	}
	const auto layers          = info.resources.layers;
	const auto full_slice_size = info.LinearLayout().slice_stride;
	auto       linear          = m_tiler.Detile(source.Handle(), source_offset, info);
	auto       copies          = info.BufferCopies(linear.offset);
	if (image.depth_id) {
		for (auto& copy: copies) {
			copy.imageSubresource.baseArrayLayer += image.stencil_subresources.base_layer;
		}
	}
	const auto transfer_bytes = DepthStencilTransferBytes(info.pixel_format);
	if (transfer_bytes != info.bytes_per_block) {
		const uint64_t texels_per_slice = static_cast<uint64_t>(info.pitch) * info.extent.height;
		EXIT_NOT_IMPLEMENTED(info.bytes_per_block != sizeof(uint16_t) ||
		                     transfer_bytes != sizeof(uint32_t) || texels_per_slice > UINT32_MAX ||
		                     texels_per_slice > UINT64_MAX / transfer_bytes);
		const uint64_t transfer_slice = texels_per_slice * transfer_bytes;
		EXIT_NOT_IMPLEMENTED(transfer_slice > UINT64_MAX / layers);
		auto promoted = m_tiler.GetScratchBuffer(transfer_slice * layers, linear.buffer);
		m_tiler.ConvertD16(
		    linear, promoted, TileManager::D16Direction::Promote,
		    info.pixel_format == vk::Format::eD32SfloatS8Uint,
		    {.width               = info.extent.width,
		     .height              = info.extent.height,
		     .layers              = layers,
		     .source_row_stride   = static_cast<uint64_t>(info.pitch) * sizeof(uint16_t),
		     .target_row_stride   = static_cast<uint64_t>(info.pitch) * sizeof(uint32_t),
		     .source_slice_stride = full_slice_size,
		     .target_slice_stride = transfer_slice});
		linear = promoted;
		copies.resize(1);
		copies[0].bufferOffset      = linear.offset;
		copies[0].bufferRowLength   = info.pitch;
		copies[0].bufferImageHeight = info.extent.height;
		copies[0].imageSubresource  = {vk::ImageAspectFlagBits::eDepth, 0, 0, layers};
		copies[0].imageExtent       = info.extent;
	}
	destination.Upload(copies, linear.buffer, linear.offset, linear.size);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureUploadBytes, linear.size);
}

void TextureCache::InitializeImage(ImageId id, uint32_t first_layer, bool guest_sampled_snapshot) {
	auto& image = m_slot_images[id];
	// Keep any previous upload buffer alive through the scope, even if the image refreshes again.
	for (auto& mirror : m_guest_sampled_images) {
		if (mirror.id == id) mirror.id = {};
	}
	TrackImage(id);
	if (image.info.metadata.compression != VideoOutCompression::Uncompressed) {
		image.RefreshComplete();
		return;
	}
	if (image.info.samples > 1) {
		return;
	}
	const bool upload = image.IsBufferModified() || image.IsCpuDirty();
	if (upload) {
		const bool prof       = RefreshProf::Enabled();
		const bool gpu_source = image.IsBufferModified();
		uint64_t   hash       = 0;
		int        same       = -1;
		auto       start      = std::chrono::steady_clock::time_point {};
		if (prof) [[unlikely]] {
			if (!gpu_source && RefreshProf::HashEnabled()) {
				hash = RefreshProf::HashGuest(image.info.data.address, image.info.data.size);
				if (image.refresh_note.hash_valid && hash != 0) {
					same = hash == image.refresh_note.hash ? 1 : 0;
				}
			}
			start = std::chrono::steady_clock::now();
		}
		const auto range = image.info.Layers(first_layer, image.info.resources.layers - first_layer);
		if (!range) {
			EXIT("TextureCache: image layers have no uniform guest slices\n");
		}
		auto* snapshot = guest_sampled_snapshot && first_layer == 0 && !gpu_source ? SnapshotGuestSampledImage(id) : nullptr;
		const auto [source, source_offset] = snapshot ? std::pair<Buffer*, uint64_t>{snapshot, 0} :
		    m_buffer_cache.ObtainBufferForImage(range->data.address, range->data.size);
		if (source == nullptr) {
			EXIT("TextureCache: failed to obtain image upload source\n");
		}
		UploadImage(image, *range, first_layer, *source, source_offset);
		image.ClearBufferModified();
		if (prof) [[unlikely]] {
			const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
			                    std::chrono::steady_clock::now() - start)
			                    .count();
			RefreshProf::NoteUpload(image, gpu_source, static_cast<uint64_t>(ns), same, false);
			image.refresh_note.hash       = hash;
			image.refresh_note.hash_valid = hash != 0;
		}
		image.refresh_note.native_is_guest = !gpu_source;
		if (RefreshProf::SkipSameMode() == 2 && !gpu_source) [[unlikely]] {
			const auto& info = image.info;
			for (uint32_t m = 0; m < std::min<uint32_t>(info.resources.levels, 16); m++) {
				image.refresh_note.level_hash[m] =
				    RefreshProf::HashGuest(info.data.address + info.mip_layout[m].offset, info.mip_layout[m].size);
			}
		}
	}
	image.RefreshComplete();
}

bool TextureCache::DeferRefresh(Image& image, const ImageViewInfo& view) {
	const auto  mode = RefreshProf::SkipSameMode();
	const auto& info = image.info;
	const auto& note = image.refresh_note;
	if (mode == 0 || view.min_lod < 256 || !note.fault_only || !note.native_is_guest ||
	    !image.IsDefinitelyCpuDirty() || image.IsMaybeCpuDirty() || image.IsBufferModified() ||
	    image.IsGpuModified() || !image.IsTracked() || image.track_addr != info.data.address ||
	    image.depth_id || info.IsDepth() || info.samples != 1 || info.resources.levels > 16 ||
	    info.metadata.compression != VideoOutCompression::Uncompressed) {
		return false;
	}
	std::array<uint64_t, 16> offsets {};
	std::array<uint64_t, 16> sizes {};
	for (uint32_t m = 0; m < info.resources.levels; m++) {
		offsets[m] = info.mip_layout[m].offset;
		sizes[m]   = info.mip_layout[m].size;
	}
	// Every byte past track_addr_end (or past the lowest fault, if a TrackImage re-armed the watch)
	// may have changed unseen.
	const auto dirty_end     = std::min(image.track_addr_end, std::max(note.fault_from, info.data.address));
	const auto first_sampled = view.base_level + view.min_lod / 256u;
	if (!RefreshProf::DirtyBelow(offsets.data(), sizes.data(), info.resources.levels,
	                             dirty_end - info.data.address, info.data.size, first_sampled)) {
		return false;
	}
	// In-session A/B: arm 0 refreshes as mode 0 would; the fault-side tracking of mode 1 stays on.
	if (PerfStats::AbOff("refresh_skip_same")) [[unlikely]] {
		return false;
	}
	const bool first = !note.deferred;
	image.refresh_note.deferred = true;
	if (mode == 2) {
		for (uint32_t m = first_sampled; m < info.resources.levels; m++) {
			if (RefreshProf::HashGuest(info.data.address + offsets[m], sizes[m]) != note.level_hash[m]) {
				RefreshProf::NoteMismatch();
				break;
			}
		}
	}
	// A deferred image is checked again at every lookup until its refresh: count only when reporting.
	if (mode == 2 || RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::NoteDefer(info.data.size, first);
	}
	return mode == 1;
}

static bool SameMetadata(const ImageMetadataInfo& a, const ImageMetadataInfo& b) {
	return a.range == b.range && a.kind == b.kind && a.clear_word == b.clear_word &&
	       a.compression == b.compression && a.stencil_compressed == b.stencil_compressed &&
	       a.clear_register_valid == b.clear_register_valid && a.dcc_alpha_msb == b.dcc_alpha_msb;
}

// A texture descriptor can still name DCC or CMASK memory the game unmapped: one console line at
// each power of two.
static void NoteUnbackedColorMetadata(uint64_t address) {
	static std::atomic<uint32_t> s_skipped {0};
	if (const auto n = s_skipped.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
		std::printf("Note: color metadata at 0x%016" PRIx64 " has no backing, texture kept (%u so far)\n",
		            address, n);
	}
}

#include "graphics/host_gpu/renderer/cache/guestColorResources.inc.h"

TextureCache::ColorClearResult TextureCache::MaterializeColorClear(ImageId id, const ImageDesc& desc,
                                                                   uint32_t metadata_base_layer) {
	ColorClearResult result {};
    if (desc.guest_cmask) {
        const auto& plan=*desc.guest_cmask;
        if (!plan.ready || plan.source.data!=desc.info.data || plan.source.extent!=desc.info.extent || plan.view!=desc.view_info || desc.info.HasMetadata() || !GuestCmaskClearCurrent(plan)) EXIT("GUEST_DRAW_REFUSED phase=metadata_plan\n");
        // CMASK 0x00, DCC 0x00 or 0x20: every block holds the planned clear color; 0xff blocks hold the data.
        if (plan.bytes.front()!=0xff) {
            std::scoped_lock lock(m_lock);
            vk::ClearValue clear{}; clear.color=plan.clear;
            ClearImage(m_scheduler.Current(),id,desc.view_info.format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},clear);
            result.path = ColorClearResult::GpuClear;
        }
        return result;
    }
    if (Common::GuestMemory::base && desc.info.HasMetadata()) {
		EXIT("GUEST_DRAW_REFUSED phase=unowned_metadata binding=%u kind=%u data=%" PRIx64 "+%" PRIx64 " metadata=%" PRIx64 "+%" PRIx64 "\n",
		     unsigned(desc.type), unsigned(desc.info.metadata.kind), desc.info.data.address, desc.info.data.size, desc.info.metadata.range.address, desc.info.metadata.range.size);
	}
	if (desc.info.metadata.kind != ImageMetadataKind::Dcc &&
	    desc.info.metadata.kind != ImageMetadataKind::Cmask) {
		return result;
	}
	const auto  range = desc.info.metadata.range;
	const auto& view  = desc.view_info;
	{
		std::scoped_lock lock {m_lock};
		auto& image         = m_slot_images[id];
		result.meta_changed = !SameMetadata(image.info.metadata, desc.info.metadata);
		image.info.metadata = desc.info.metadata;
		// Native color metadata must not retain a reused HTile clear flag.
		result.erased = m_surface_metas.erase(range.address) != 0;
		EraseEvictedClears(range);
		if (range.size == 0 || view.level_count != 1) {
			result.path = ColorClearResult::NoRange;
			return result;
		}
	}
	const auto layers = desc.info.TransferLayers();
	// Color metadata slices consist of complete 4 KiB blocks.
	constexpr uint64_t MetadataBlockSize = 0x1000;
	if (!range.Valid() || range.address % MetadataBlockSize != 0 || layers == 0 ||
	    range.size % layers != 0 || (range.size / layers) % MetadataBlockSize != 0) {
		EXIT("TextureCache: color metadata slices must contain aligned 4 KiB blocks\n");
	}
	const bool volume_texture = desc.info.IsVolume() && view.type == vk::ImageViewType::e3D;
	const auto first          = volume_texture ? 0u : metadata_base_layer;
	const auto image_first    = volume_texture ? 0u : view.base_layer;
	const auto count =
	    volume_texture ? std::max(desc.info.extent.depth >> view.base_level, 1u) : view.layer_count;
	if (first >= layers || count > layers - first) {
		EXIT("TextureCache: color view exceeds its native metadata slices\n");
	}
	const auto slice_size = range.size / layers;
	// Each slice holds the viewed mip's metadata in one run; DCC mips past the first tail mip
	// have none. FindImage moves base_level only for one-mip descriptors, which keep the slice.
	TileSizeOffset mip {.size = static_cast<uint32_t>(slice_size)};
	if (desc.info.metadata.kind == ImageMetadataKind::Dcc && desc.info.resources.levels > 1) {
		std::array<TileSizeOffset, 16> mips {};
		TileSizeAlign                  total {};
		(void)TileGetDccSize(desc.info.extent.width, desc.info.extent.height, layers,
		                     desc.info.bytes_per_block, desc.info.resources.levels,
		                     desc.info.tile_mode, total, 0, mips.data());
		mip = mips[view.base_level];
	}
	if (mip.size == 0) {
		result.path = ColorClearResult::NoMip;
		return result;
	}
	const GuestRange viewed {range.address + slice_size * first + mip.offset,
	                         slice_size * (count - 1) + mip.size};
	const auto run = [&](uint32_t slice) { return viewed.address + slice_size * slice; };
	if (m_buffer_cache.IsRegionGpuModified(viewed.address, viewed.size)) {
		std::array<vk::ClearAttachment, TileManager::ColorClearSlots> clears {};
		uint32_t keys = 0;
		for (uint32_t key = 0; key < clears.size(); key++) {
			clears[key].aspectMask = vk::ImageAspectFlagBits::eColor;
			if (DecodeColorClear(desc, static_cast<uint8_t>(key << 5u),
			                     clears[key].clearValue.color)) {
				keys |= 1u << key;
			}
		}
		// No selected key to clear, or none left since the last check. A target rebound while no
		// checked metadata was forgotten (mipmapped DCC targets bind each mip every frame) reuses
		// its last result instead of looking up every slice and key again.
		const Image::ColorClearCheck check {viewed.address, slice_size, mip.size, count, keys,
		                                    m_buffer_cache.ColorMetadataEpoch()};
		{
			std::scoped_lock lock {m_lock};
			if (m_slot_images[id].color_clear_check == check) {
				result.path  = ColorClearResult::SameCheck;
				result.check = check;
				return result;
			}
		}
		bool checked = true;
		for (uint32_t slice = 0; slice < count && checked; slice++) {
			checked = m_buffer_cache.IsColorMetadataChecked(run(slice), mip.size, keys);
		}
		if (checked) {
			std::scoped_lock lock {m_lock};
			m_slot_images[id].color_clear_check = check;
			result.path  = ColorClearResult::Checked;
			result.check = check;
			return result;
		}
		const bool expand = desc.type != BindingType::VideoOut;
		// KYTY_TC_LOCK_ORDER: the write binding below waits for priority operations, which deliver
		// labels through m_lock. Wait for them here, without m_lock.
		if (expand && TcLockOrder()) [[unlikely]] {
			if (const auto tick = m_buffer_cache.WritePublishTick(viewed.address, viewed.size)) {
				m_scheduler.WaitPriorityOperations(tick);
			}
		}
		{
			std::scoped_lock lock {m_lock};
			auto&            image = m_slot_images[id];
			// Compressed images cannot upload, so they must already hold native contents.
			const bool native_current = (image.usage.render_target || image.IsGpuModified()) &&
			                            !image.IsBufferModified() && !image.IsCpuDirty();
			// 2D-array attachment views select 2D layers or, of a volume, depth slices.
			if (m_graphics.conditional_rendering_enabled &&
			    LibKernel::Memory::IsBacked(viewed.address, viewed.size) &&
			    count <= m_graphics.GetPhysicalDeviceProperties().limits.maxFramebufferLayers &&
			    (image.backing.usage & vk::ImageUsageFlagBits::eColorAttachment) &&
			    (m_graphics.GetFormatProperties(view.format).optimalTilingFeatures &
			     vk::FormatFeatureFlagBits::eColorAttachment) &&
			    (desc.info.metadata.compression == VideoOutCompression::Uncompressed ||
			     native_current) &&
			    // Still pending (not expected, see WritePublishTick): read the metadata instead.
			    !(expand && TcLockOrder() && m_buffer_cache.WritePublishTick(viewed.address, viewed.size) != 0)) {
				// The GPU selects each slice's clear, so the CPU never waits for the metadata.
				Common::DebugCounters::Add(Common::DebugCounters::Counter::ColorMetadataChecks);
				InitializeImage(id);
				const auto [buffer, offset] =
				    m_buffer_cache.ObtainBuffer(viewed.address, viewed.size, expand);
				const auto predicates = m_tiler.CheckColorClear(
				    {buffer->Handle(), offset, viewed.size}, slice_size, count, keys, expand);
				for (uint32_t slice = 0; slice < count && expand; slice++) {
					m_buffer_cache.MarkColorMetadataChecked(run(slice), mip.size, keys);
				}
				const auto command = m_scheduler.Current().Handle();
				const auto area    = BeginColorRendering(image, view.format, view.base_level,
				                                         image_first, count, nullptr, command);
				vk::ClearRect rect {.rect = area, .layerCount = 1};
				for (uint32_t slice = 0; slice < count; slice++) {
					rect.baseArrayLayer = slice;
					for (uint32_t key = 0; key < clears.size(); key++) {
						if ((keys & (1u << key)) != 0) {
							const vk::ConditionalRenderingBeginInfoEXT predicate {
							    .buffer = predicates,
							    .offset = (slice * clears.size() + key) * sizeof(uint32_t)};
							command.beginConditionalRenderingEXT(&predicate);
							command.clearAttachments(1, &clears[key], 1, &rect);
							command.endConditionalRenderingEXT();
						}
					}
				}
				command.endRendering();
				// Predicated per key: not known to cover the whole level.
				CommitGpuWrite(image, view.base_level, 1, false);
				result.path = ColorClearResult::GpuClear;
				return result;
			}
		}
		result.path = ColorClearResult::ReadMemory;
		// Finish native metadata writes before reading backing bytes. This can submit the
		// scheduler, so discovery runs before final draw uploads and never holds the texture
		// lock across it.
		Common::DebugCounters::ScopedTimer timer(
		    Common::DebugCounters::Counter::ColorMetadataReadbacks,
		    Common::DebugCounters::Counter::ColorMetadataReadbackNs);
		m_buffer_cache.ReadMemory(viewed.address, viewed.size, false);
	} else {
		result.path  = ColorClearResult::Plain;
		result.quiet = count <= 4;
		result.check = {.address = viewed.address, .stride = slice_size, .size = mip.size, .count = count};
	}
	for (uint32_t slice = 0; slice < count; slice++) {
		const auto address = run(slice);
		uint8_t code = 0;
		GpuCapture::Touch(address, sizeof(code));
		// Unmapped metadata holds no clear to apply: the texture keeps its contents.
		if (!LibKernel::Memory::TryReadBacking(address, &code, sizeof(code))) {
			NoteUnbackedColorMetadata(address);
			continue;
		}
		if (slice < 4) {
			result.codes |= uint32_t {code} << (8u * slice);
		}
		vk::ClearValue clear {};
		if (!DecodeColorClear(desc, code, clear.color)) {
			continue;
		}
		result.quiet = false;
		std::array<uint8_t, MetadataBlockSize> block;
		std::array<uint8_t, MetadataBlockSize> codes;
		codes.fill(code);
		bool uniform = true;
		for (uint64_t offset = 0; uniform && offset < mip.size; offset += block.size()) {
			const auto size = std::min<uint64_t>(block.size(), mip.size - offset);
			if (!LibKernel::Memory::TryReadBacking(address + offset, block.data(), size)) {
				NoteUnbackedColorMetadata(address + offset);
				uniform = false;
				break;
			}
			uniform = std::memcmp(block.data(), codes.data(), size) == 0;
		}
		if (!uniform) {
			continue;
		}
		{
			std::scoped_lock lock {m_lock};
			const auto& image = m_slot_images[id];
			const bool depth = image.info.IsDepth();
			if (depth) {
				const auto value = HostDepthClear(image.backing.format, clear.color.float32[0]);
				clear.depthStencil = {value, 0u};
			}
			ClearImage(m_scheduler.Current(), id, depth ? image.backing.format : view.format,
			           {depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
			            view.base_level, view.level_count,
			            image_first + slice, 1}, clear);
			result.cleared = true;
		}
		// Publish the conversion's expanded keys without treating them as guest writes
		// to overlapping image data. Invalidate the buffer before updating its backing.
		if (desc.type != BindingType::VideoOut) {
			block.fill(0xff);
			m_buffer_cache.InvalidateMemory(address, mip.size);
			for (uint64_t offset = 0; offset < mip.size; offset += block.size()) {
				const auto size = std::min<uint64_t>(block.size(), mip.size - offset);
				LibKernel::Memory::WriteBacking(address + offset, block.data(), size);
			}
		}
	}
	return result;
}

void TextureCache::RefreshImage(ImageId id, const ImageViewInfo* view, bool guest_sampled_snapshot) {
	auto& image = m_slot_images[id];
	if (image.depth_id &&
	    (m_slot_images[image.depth_id].info.metadata.stencil_compressed ||
	     m_slot_images[image.depth_id].info.samples != 1)) {
		return;
	}
	// Keeps the shortened watch: writes past it stay unseen until a refresh re-reads them.
	if (view != nullptr && DeferRefresh(image, *view)) {
		return;
	}
	TrackImage(id);
	if (image.IsMaybeCpuDirty()) {
		image.ResolveMaybeCpuHash(image.HashGuestEdges());
	}
	bool cpu_dirty = image.IsBufferModified() || image.IsDefinitelyCpuDirty();
	if (image.info.metadata.compression != VideoOutCompression::Uncompressed) {
		if (cpu_dirty) {
			EXIT("TextureCache: compressed guest image refresh is unsupported\n");
		}
		return;
	}
	if (!cpu_dirty) {
		return;
	}
	InitializeImage(id, 0, guest_sampled_snapshot);
}

ImageId TextureCache::FindStencilPlane(const Image& depth, GuestRange range) const {
	for (const auto id: depth.stencil_ids) {
		if (m_slot_images[id].info.data == range) {
			return id;
		}
	}
	return {};
}

ImageId TextureCache::AssociateStencil(ImageId depth_id, GuestRange stencil) {
	if (!stencil.Valid()) {
		EXIT("TextureCache: invalid stencil association range\n");
	}
	auto& depth = m_slot_images[depth_id];
	if (!depth.info.IsDepth() || !depth.info.HasStencil()) {
		EXIT("TextureCache: stencil association requires a depth/stencil image\n");
	}

	ImageId association = FindStencilPlane(depth, stencil);
	if (!association) {
		ForEachImageWithAddress(stencil.address, [&](ImageId id, Image& owner) {
			if (owner.info.data == stencil && owner.info.extent == depth.info.extent &&
			    DataAspect(owner.info.pixel_format) != vk::ImageAspectFlagBits::eDepth) {
				association = id;
			}
		});
	}
	if (!association) {
		ImageInfo info {};
		info.data   = stencil;
		info.extent = depth.info.extent;
		association = InsertImage(info);
	}
	auto& record = m_slot_images[association];
	TouchImage(record);
	if (record.depth_id != depth_id || record.stencil_subresources != depth.stencil_subresources) {
		// A standalone stencil target can become the stencil plane of this combined target.
		// Preserve its last GPU writes before the record begins referring to its new owner.
		if (!record.depth_id && record.backing.format == vk::Format::eS8Uint &&
		    record.IsGpuModified()) {
			RefreshImage(association);
			EXIT_NOT_IMPLEMENTED(record.backing.samples != 1 || depth.backing.samples != 1);
			const auto linear = m_tiler.GetScratchBuffer(record.info.LinearSize());
			auto       copies = record.info.BufferCopies(linear.offset);
			record.Download(copies, linear.buffer, linear.offset, linear.size);
			for (auto& copy: copies) {
				copy.imageSubresource.baseArrayLayer += depth.stencil_subresources.base_layer;
			}
			depth.Upload(copies, linear.buffer, linear.offset, linear.size);
		}
		ImageInfo plane {};
		plane.data         = stencil;
		plane.pixel_format = vk::Format::eS8Uint;
		plane.guest_format = Prospero::BufferFormat::k8UInt;
		plane.type         = depth.info.type;
		plane.extent       = depth.info.extent;
		plane.resources    = {depth.stencil_subresources.level_count,
		                      depth.stencil_subresources.layer_count};
		plane.tile_mode    = depth.info.tile_mode;
		plane.pitch =
		    plane.IsTiled() ? TileGetRenderTargetPitch(plane.extent.width, 1) : depth.info.pitch;
		plane.bytes_per_block = 1;
		plane.UpdateSize();
		if (record.depth_id != depth_id) {
			if (record.depth_id) {
				std::erase(m_slot_images[record.depth_id].stencil_ids, association);
			}
			depth.stencil_ids.push_back(association);
		}
		// The record may be an ordinary image a heap pins: as an association it stops being current.
		record.HeapChanged();
		m_image_index_epoch++;
		if (record.registered) {
			CountAliasClass(record.info, -1);
		}
		record.info                 = plane;
		if (record.registered) {
			CountAliasClass(record.info, 1);
		}
		record.depth_id             = depth_id;
		record.stencil_subresources = depth.stencil_subresources;
	}

	return association;
}

uint32_t TextureCache::FindImageMemoMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<uint32_t>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_FIND_IMAGE_MEMO");
		return value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
	}));
	return mode;
}

// KYTY_FIND_IMAGE_MEMO. A search is kept only when its result came straight from the candidate
// scan (same backing, or the stencil plane of a depth image), no candidate could block-alias the
// description, and nothing was inserted, freed or merged. Its outcome then depends only on the
// description (identical, by the caller's contract), the candidate list and, per candidate,
// fields that change only together with m_image_index_epoch (registration, range, stencil
// association, which also rewrites the record's info). While the epoch is unchanged the same
// search gives the same image, so a hit skips the description checks and the scan. The per-bind
// rest (view offset, access tick, LRU touch, metadata clears, video-out check) still runs.
LibKernel::Memory::DirectCpuStatus TextureCache::GuestComputeClean(uint64_t address,uint64_t size,bool retry_lock) {
 using namespace LibKernel::Memory;
 const auto refuse=[&](const char* site,uint64_t conflict=0,uint64_t conflict_size=0,DirectCpuStatus status=DirectCpuStatus::CoherenceUnavailable) {
  return GpuCodeRefuse(site,"address,size,conflict,conflict_size",{address,size,conflict,conflict_size},nullptr,nullptr,status);
 };
 std::unique_lock lock(m_lock,std::try_to_lock);
 if(!lock.owns_lock()) return refuse("compute.scope.texture_lock",0,0,retry_lock ? DirectCpuStatus::RetryAuthority : DirectCpuStatus::CoherenceUnavailable);
 for(const auto& [base,metadata]:m_surface_metas) {
  if(base<address+size && address<base+metadata.size) return refuse("compute.scope.texture_metadata",base,metadata.size);
 }
 for(const auto id:FindImagesInPages(address,size)) {
  const auto& image=m_slot_images[id];
  const auto data=image.info.data;
  if(image.IsGpuModified()) return refuse("compute.scope.texture_dirty",data.address,data.size);
  if(image.info.HasMetadata() || image.info.HasStencil()) {
   // Which half refused: metadata kind, stencil, clean planes, plane-of-a-depth, linked planes, HTile clear state.
   bool htile_state=false;
   for(const auto& entry:m_surface_metas) htile_state|=entry.second.depth_address==data.address;
   return GpuCodeRefuse("compute.scope.texture_auxiliary","address,size,conflict,conflict_size,metadata_kind,stencil,clean_planes,depth_id,stencil_ids,htile_state",{address,size,data.address,data.size,uint64_t(image.info.metadata.kind),uint64_t(image.info.HasStencil()),0,uint64_t(bool(image.depth_id)),image.stencil_ids.size(),uint64_t(htile_state)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  }
  if(data.address<address || data.End()>address+size) return refuse("compute.scope.texture_outside_alias",data.address,data.size);
 }
 return DirectCpuStatus::Ready;
}
bool TextureCache::NativeYieldContained(uint64_t address,uint64_t size,bool inside_pages) {
 // Same pages as YieldNativeBiased's retirement.
 const uint64_t begin=address-address%TRACKER_PAGE_SIZE,end=address+size+(TRACKER_PAGE_SIZE-(address+size)%TRACKER_PAGE_SIZE)%TRACKER_PAGE_SIZE;
 std::scoped_lock lock(m_lock);
 for(const auto& [base,metadata]:m_surface_metas) if(base<end && begin<base+metadata.size) return false;
 bool contained=true;
 ForEachImageInRegion(begin,end-begin,[&](ImageId,Image& image) {
  // An image past the pages is downloaded whole first (RecordNativePublication), so only its associated state matters.
  // A depth image takes along only the HTile clear state linked to its surface (FreeImage).
  bool htile_state=false;
  if(image.info.IsDepth()) for(const auto& entry:m_surface_metas) htile_state|=entry.second.depth_address==image.info.data.address;
  const bool links=image.info.HasStencil() || image.depth_id || !image.stencil_ids.empty();
  contained=!image.info.HasMetadata() && !htile_state && !links &&
            (!inside_pages || (image.info.data.address>=begin && image.info.data.End()<=end));
  return !contained;
 });
 return contained;
}
void TextureCache::TraceScopeDirtyImages(uint64_t address,uint64_t size) {
 std::scoped_lock lock(m_lock);
 for(const auto id:FindImagesInRegion(address,size)) {
  const auto& image=m_slot_images[id];
  const auto& info=image.info;
  std::fprintf(stderr,"GUEST_SCOPE_DIRTY_IMAGE image=%llx+%llx serial=%llu guest_format=%u pixel_format=%u extent=%ux%ux%u levels=%u layers=%u tile=%u "
      "render_target=%u storage=%u video_out=%u is_target=%u shader_write=%u gpu_modified=%u cpu_dirty=%u buffer_modified=%u gpu_write_seq=%llu read_watch=%u siblings=%u metadata=%u\n",
      (unsigned long long)info.data.address,(unsigned long long)info.data.size,(unsigned long long)image.serial,unsigned(info.guest_format),unsigned(info.pixel_format),
      info.extent.width,info.extent.height,info.extent.depth,unsigned(info.resources.levels),unsigned(info.resources.layers),unsigned(info.tile_mode),
      unsigned(image.usage.render_target),unsigned(image.usage.storage),unsigned(image.usage.video_out),unsigned(image.binding.is_target),unsigned(image.binding.shader_write),
      unsigned(image.IsGpuModified()),unsigned(image.IsCpuDirty()),unsigned(image.IsBufferModified()),(unsigned long long)image.gpu_write_seq,
      0u,unsigned(image.guest_siblings),unsigned(info.HasMetadata()));
 }
}
bool TextureCache::CanBatchGuestComputeDownload(uint64_t address,uint64_t size) {
 std::scoped_lock lock(m_lock);
 for(const auto id:FindImagesInRegion(address,size)) {
  const auto& info=m_slot_images[id].info;
  // shortcut: keep linear color conversion on the serial path until it preserves row padding.
  if(!info.IsTiled() && info.GetColorTransform()!=ColorTransform::None) return false;
 }
 return true;
}
GuestRange TextureCache::RecordGuestComputeDownload(uint64_t address,uint64_t size,uint64_t publish_address,const LibKernel::Memory::DirectGpuResourceBatch& owner,Buffer& result,ImageId mip_image,uint32_t mip_level) {
 using namespace LibKernel::Memory;
 if(!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || result.Mapped().size()<size ||
    m_scheduler.Context().GuestComputeOwner().get()!=&owner || !owner.ContainsBacking(publish_address,size,true))
  throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_readback_owner");
 GuestRange publication{publish_address,size};
 {
  const auto select=[&] {
   ImageId selected{};
   for(const auto id:FindImagesInRegion(address,size)) {
    const auto& image=m_slot_images[id];
    if(selected || image.info.data!=GuestRange{address,size} || image.info.HasMetadata() || image.info.HasStencil() ||
       !image.SafeToDownload() || !CanDownload(image)) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_readback_shape");
    selected=id;
   }
   if(!selected) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_readback_missing");
   return selected;
  };
  const auto mip_publication=[&](ImageId id) -> GuestRange {
   if(id!=mip_image) return {};
   const auto& image=m_slot_images[id];
   const auto& info=image.info;
   if(!image.registered || image.binding.needs_rebind || info.type!=Prospero::ImageType::kColor2D ||
      !info.IsTiled() || info.resources.levels<=1 || mip_level>=info.resources.levels ||
      mip_level>=image.backing.mip_levels || info.resources.layers!=1 || info.samples!=1 ||
      info.GetColorTransform()!=ColorTransform::None || info.tiling.texel_width!=1 ||
      info.tiling.texel_height!=1 || info.tiling.block.bytes_per_element<4 ||
      ImageAspectMask(image.backing.format)!=vk::ImageAspectFlagBits::eColor) return {};
   const auto& mip=info.mip_layout[mip_level];
   if(!mip.size || mip.offset>size || mip.size>size-mip.offset) return {};
   return {publish_address+mip.offset,mip.size};
  };
  std::unique_lock lock(m_lock);
  auto selected=select();
  auto mip_range=mip_publication(selected);
  const auto seed=[&](GuestRange range) {
   lock.unlock();
   const auto offset=range.address-publish_address;
   if(owner.CopyBacking(range.address,result.Mapped().subspan(offset,range.size))!=DirectCpuStatus::Ready)
    throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_padding");
   result.Flush(offset,range.size);
   lock.lock();
   selected=select();
  };
  const auto& image=m_slot_images[selected];
  const auto extent=vk::blockExtent(image.backing.format);
  if(image.info.ReadbackOverwritesBacking() && extent[0]==1 && extent[1]==1 && extent[2]==1 &&
     ImageAspectMask(image.backing.format)==vk::ImageAspectFlagBits::eColor &&
     vk::blockSize(image.backing.format)==image.info.tiling.block.bytes_per_element) {
   if(PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestImageReadbackSeedAvoidedBytes,size);
  } else if(mip_range.Empty()) {
   seed(publication);
  } else {
   // Seed the full tile span, including any mip tail shared with other levels.
   seed(mip_range);
   if(mip_publication(selected)==mip_range) {
    publication=mip_range;
   } else {
    seed(publication);
    mip_range={};
   }
  }
  auto& source=m_slot_images[selected];
  const bool single_mip=!mip_range.Empty();
  DownloadImage(source,result,0,size,single_mip ? 1u : source.info.resources.levels,
                owner.ReadbackCpuAccess(publication.address,publication.size),single_mip ? mip_level : 0u);
  if(single_mip && PerfStats::BindProfEnabled()) {
   PerfStats::Add(PerfStats::Counter::GuestImageSingleMipReadbacks,1);
   PerfStats::Add(PerfStats::Counter::GuestImageReadbackSeedAvoidedBytes,size-publication.size);
  }
 }
 vk::BufferMemoryBarrier barrier{};barrier.srcAccessMask=vk::AccessFlagBits::eTransferWrite|vk::AccessFlagBits::eShaderWrite;barrier.dstAccessMask=vk::AccessFlagBits::eHostRead;barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.buffer=result.Handle();barrier.size=size;
 m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&barrier,0,nullptr);
 return publication;
}
void TextureCache::CompleteGuestComputeDownload(uint64_t address,uint64_t size) {
 std::scoped_lock lock(m_lock);for(const auto id:FindImagesInRegion(address,size)) m_slot_images[id].ClearGpuModified();
}
// try_lock: the caller may already hold m_lock, and lock() by the owner exits. Another holder releases it soon.
// shortcut: 1 ms bound, then the caller refuses; ask the lock for its owner if contention makes this refuse.
static thread_local bool t_patient_locks=false;
void TextureCache::PatientLocks(bool patient) noexcept { t_patient_locks=patient; }
static bool LockBriefly(std::unique_lock<TrackingSpinLock>& lock) {
 // A take-back's last resort waits 100 ms (PatientLocks), still bounded.
 for(const auto until=std::chrono::steady_clock::now()+std::chrono::milliseconds(t_patient_locks ? 100 : 1);!lock.try_lock();) {
  if(std::chrono::steady_clock::now()>=until) return false;
  std::this_thread::yield();
 }
 return true;
}
bool TextureCache::RecordNativePublication(uint64_t address,uint64_t size,bool may_record,std::shared_ptr<std::atomic<bool>>& write_failed,const char** cause,GuestRange* object) {
 const auto refuse=[&](const char* site,GuestRange range={}) { if(cause) *cause=site; if(object && !range.Empty()) *object=range; return false; };
 std::unique_lock lock(m_lock,std::defer_lock);
 if(!LockBriefly(lock)) return refuse("prepare.native_yield.record_locked");
 std::vector<ImageId> ids;
 // An image DownloadImageMemory cannot download refuses below: its bytes stay GPU-only.
 for(const auto id:FindImagesInRegion(address,size)) if(m_slot_images[id].IsGpuModified()) ids.push_back(id);
 if(!ids.empty() && !may_record) return refuse("prepare.native_yield.record_scope");
 // Each download rewrites its whole range: a newer partial write cannot vouch for the overlap, whatever the order.
 // Search the whole footprint, not the request: an image outside the request may still share pages with a selected one.
 for(const auto id:ids) {
  const auto& data=m_slot_images[id].info.data;
  for(const auto other:FindImagesInRegion(data.address,data.size))
   if(other!=id && m_slot_images[other].IsGpuModified()) {
    PerfStats::Add(PerfStats::Counter::NativeRefuseUnordered,1);
    const auto& with=m_slot_images[other].info.data;
    return refuse("prepare.native_yield.unordered",with);
   }
 }
 if(!ids.empty()) write_failed=std::make_shared<std::atomic<bool>>(false);
 for(const auto id:ids) if(!DownloadImageMemory(id,nullptr,false,{},write_failed)) {
  auto& image=m_slot_images[id];
  return refuse("prepare.native_yield.undownloadable",image.info.data);
 }
 return true;
}
bool TextureCache::NativeWriterAlone(ImageId id) {
 std::scoped_lock lock(m_lock);
 const auto& data=m_slot_images[id].info.data;
 for(const auto other:FindImagesInRegion(data.address,data.size)) if(other!=id && m_slot_images[other].IsGpuModified()) return false;
 return true;
}
void TextureCache::FinishNativePublication(uint64_t address,uint64_t size) {
 std::scoped_lock lock(m_lock);
 for(const auto id:FindImagesInRegion(address,size)) {
  auto& image=m_slot_images[id];
  image.ClearGpuModified();
 }
}
std::optional<bool> TextureCache::HasGpuModifiedImage(uint64_t address,uint64_t size) {
 std::unique_lock lock(m_lock,std::defer_lock);
 if(!LockBriefly(lock)) return std::nullopt;
 for(const auto id:FindImagesInRegion(address,size)) if(m_slot_images[id].IsGpuModified()) return true;
 return false;
}
std::optional<std::vector<GuestRange>> TextureCache::GpuModifiedImageRanges(uint64_t address,uint64_t size) {
 std::unique_lock lock(m_lock,std::defer_lock);
 if(!LockBriefly(lock)) return std::nullopt;
 std::vector<GuestRange> ranges;
 for(const auto id:FindImagesInRegion(address,size)) if(m_slot_images[id].IsGpuModified()) ranges.push_back(m_slot_images[id].info.data);
 return ranges;
}
std::optional<std::vector<GuestRange>> TextureCache::GpuModifiedStencilPlanes(uint64_t address,uint64_t size) {
 std::unique_lock lock(m_lock,std::defer_lock);
 if(!LockBriefly(lock)) return std::nullopt;
 std::vector<GuestRange> ranges;
 for(const auto id:FindImagesInRegion(address,size)) for(const auto plane:m_slot_images[id].stencil_ids)
  if(m_slot_images[plane].IsGpuModified()) ranges.push_back(m_slot_images[plane].info.data);
 return ranges;
}
bool TextureCache::KeepGuestComputeImage(uint64_t address,uint64_t size,std::unique_ptr<Buffer>& postimage) {
 // shortcut: retain one published color image, until several surviving outputs have measured reuse.
 constexpr uint64_t limit=32*1024*1024;
 if(!postimage || size>limit || EopAtGpu::Enabled() || m_graphics.host_memory_import_enabled) return false;
 std::scoped_lock lock(m_lock);
 const auto images=FindImagesInRegion(address,size);
 if(images.size()!=1) return false;
 const auto id=images.front();
 const auto& image=m_slot_images[id];
 const auto& info=image.info;
 if(info.data!=GuestRange{address,size} || info.IsDepth() || info.HasStencil() || info.HasMetadata() ||
    info.GetColorTransform()!=ColorTransform::None || info.samples!=1 || info.resources.levels!=1 ||
    info.resources.layers!=1 || image.usage.render_target || image.usage.video_out || image.depth_id ||
    image.guest_siblings || image.heap_refs.load(std::memory_order_relaxed)!=0 ||
    image.IsGpuModified() || image.IsBufferModified() || image.IsCpuDirty()) return false;
 // The source fence already retired. Detach from the cache and its page watches before ending the scope.
 if(m_guest_compute_image_mirror.id) m_slot_images.erase(m_guest_compute_image_mirror.id);
 m_download_images.erase(id);
 UnregisterImage(id);
 m_guest_compute_image_mirror={id,std::move(postimage)};
 return true;
}
void TextureCache::TryReuseGuestComputeImage(const ImageDesc& desc) {
 const auto id=m_guest_compute_image_mirror.id;
 if(!id || desc.type!=BindingType::Texture || desc.heap || !GuestGpu::IsGpuThread()) return;
 const auto& context=m_scheduler.Context();
 const auto owner=context.GuestComputeOwner();
 if(!owner || context.HasGuestDrawTargets() || EopAtGpu::Enabled() || m_graphics.host_memory_import_enabled) return;
 auto& image=m_slot_images[id];
 const auto& before=image.info;
 const auto& desired=desc.info;
 if(desired.HasMetadata() || desired.HasStencil() || desired.IsDepth() ||
    !SameBacking(before,desired,true) || before.guest_format!=desired.guest_format ||
    before.resources!=desired.resources || before.pitch!=desired.pitch ||
    before.mip_layout!=desired.mip_layout || before.tiled_slice_stride!=desired.tiled_slice_stride ||
    before.first_tail_level!=desired.first_tail_level ||
    std::memcmp(&before.tiling,&desired.tiling,sizeof(before.tiling))!=0) return;
 const auto [address,size]=desired.data;
 if(!owner->ContainsReadOnlyBacking(address,size) || !FindImagesInRegion(address,size).empty() || m_buffer_cache.HasGpuDirtyBytes(address,size) ||
    m_buffer_cache.IsRegionGpuModified(address,size)) return;
 const auto bytes=m_guest_compute_image_mirror.postimage->Mapped().first(size);
 if(!owner->MatchesBacking(address,bytes)) {
  PerfStats::Add(PerfStats::Counter::GuestImageMirrorCompareRefused,1);
  return;
 }
 EXIT_IF(image.registered || image.IsTracked() || image.binding.is_bound);
 RegisterImage(id);
 m_guest_compute_image_mirror={};
 PerfStats::Add(PerfStats::Counter::GuestImageMirrorReuseBytes,size);
}

bool TextureCache::CanSnapshotGuestSampledImage(const ImageInfo& info) {
 const auto [address,size]=info.data;
 const auto& context=m_scheduler.Context();
 const auto owner=context.GuestComputeOwner();
 // shortcut: only large tiled color inputs pay for a private upload snapshot.
 return owner && size>=1024*1024 && size<=32*1024*1024 && size%4==0 && info.IsTiled() &&
        !info.IsDepth() && !info.HasStencil() && !info.HasMetadata() && info.samples==1 &&
        !EopAtGpu::Enabled() && !LateRead::Enabled() && !GpuCapture::Enabled() &&
        context.GuestDrawAttachmentSnapshot(address,size).empty() &&
        owner->ReadOnlyHostBacking(address,size)!=0 && !m_buffer_cache.HasGpuDirtyBytes(address,size) &&
        !m_buffer_cache.IsRegionGpuModified(address,size);
}

Buffer* TextureCache::SnapshotGuestSampledImage(ImageId id) {
 const auto& image=m_slot_images[id];
 const auto& info=image.info;
 if(!CanSnapshotGuestSampledImage(info) || image.depth_id || image.usage.render_target || image.usage.video_out ||
    image.guest_siblings || image.heap_refs.load(std::memory_order_relaxed)!=0) return nullptr;
 const auto [address,size]=info.data;
 constexpr uint64_t capacity=256*1024*1024;
 uint64_t used=0;
 for(const auto& mirror:m_guest_sampled_images) used+=mirror.bytes->Size();
 while(size>capacity-used) {
  // Only evict detached images. Active snapshot buffers can still feed recorded GPU commands.
  const auto evict=std::ranges::find_if(m_guest_sampled_images,[](const auto& mirror) { return mirror.parked; });
  if(evict==m_guest_sampled_images.end()) return nullptr;
  used-=evict->bytes->Size();
  m_slot_images.erase(evict->id);
  m_guest_sampled_images.erase(evict);
 }
 const auto flags=vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
 auto bytes=std::make_unique<Buffer>(m_graphics,m_scheduler,MemoryUsage::Upload,0,flags,size,false,/*host_cached=*/true);
 if(m_scheduler.Context().GuestComputeOwner()->CopyBacking(address,bytes->Mapped().first(size))!=LibKernel::Memory::DirectCpuStatus::Ready)
  return nullptr;
 bytes->Flush(0,size);
 // The same immutable bytes serve as the Vulkan upload and as the proof for later bindings.
 m_guest_sampled_images.push_back({id,std::move(bytes)});
 PerfStats::Add(PerfStats::Counter::GuestSampledSnapshotBytes,size);
 return m_guest_sampled_images.back().bytes.get();
}

void TextureCache::ParkGuestSampledImages() {
 std::scoped_lock lock(m_lock);
 std::erase_if(m_guest_sampled_images,[&](auto& mirror) {
  if(mirror.parked) return false;
  if(!mirror.id) return true;
  const auto& image=m_slot_images[mirror.id];
  if(!image.registered || image.IsCpuDirty() || image.IsGpuModified() || image.IsBufferModified() ||
     !image.refresh_note.native_is_guest || image.binding.is_bound || image.binding.needs_rebind ||
     image.info.HasMetadata() || image.depth_id || image.usage.render_target || image.usage.video_out ||
     image.guest_siblings || image.heap_refs.load(std::memory_order_relaxed)!=0) return true;
  m_download_images.erase(mirror.id);
  UnregisterImage(mirror.id);
  mirror.parked=true;
  return false;
 });
}

void TextureCache::TryReuseGuestSampledImage(const ImageDesc& desc) {
 const auto& wanted=desc.info;
 const auto [address,size]=wanted.data;
 bool checked=false;
 for(auto it=m_guest_sampled_images.begin();it!=m_guest_sampled_images.end();++it) {
  if(!it->parked) continue;
  const auto& kept=m_slot_images[it->id].info;
  if(!SameBacking(kept,wanted,true) || kept.guest_format!=wanted.guest_format || kept.resources!=wanted.resources ||
     kept.pitch!=wanted.pitch || kept.mip_layout!=wanted.mip_layout || kept.tiled_slice_stride!=wanted.tiled_slice_stride ||
     kept.first_tail_level!=wanted.first_tail_level || std::memcmp(&kept.tiling,&wanted.tiling,sizeof(kept.tiling))!=0) continue;
  if(!checked) {
   if(!CanSnapshotGuestSampledImage(wanted) || !FindImagesInRegion(address,size).empty()) return;
   checked=true;
  }
  if(!m_scheduler.Context().GuestComputeOwner()->MatchesBacking(address,it->bytes->Mapped().first(size))) continue;
  RegisterImage(it->id);
  it->parked=false;
  std::rotate(it,it+1,m_guest_sampled_images.end());
  PerfStats::Add(PerfStats::Counter::GuestSampledSnapshotReuseBytes,size);
  return;
 }
}
void TextureCache::DownloadGuestCompute(uint64_t address,uint64_t size,uint64_t publish_address,LibKernel::Memory::DirectGpuResourceBatch& owner) {
 using namespace LibKernel::Memory;
 Buffer result(m_graphics,m_scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer,size);
 const auto retire=[&](void*) { if(owner.WaitGpuRetired()!=DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=local_image_readback_fence\n"); };
 std::unique_ptr<void,decltype(retire)> completion(&owner,retire);
 const auto publication=RecordGuestComputeDownload(address,size,publish_address,owner,result);
 completion.reset();
 const auto offset=publication.address-publish_address;
 result.Invalidate(offset,publication.size);
 if(owner.PublishRetiredBacking(publication.address,result.Mapped().subspan(offset,publication.size))!=DirectCpuStatus::Ready)
  throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_publication");
 CompleteGuestComputeDownload(address,size);
}
bool TextureCache::MatchesBorrowedGuestImage(ImageId id,const ImageDesc& desc) const {
 if(!id || (desc.type!=BindingType::Texture && desc.type!=BindingType::Storage) || desc.heap || desc.info.HasMetadata()) return false;
 const auto* image=m_slot_images.try_get(id);
 return image && image->registered && image->IsGpuModified() && !image->IsCpuDirty() && !image->IsBufferModified() &&
        !image->binding.needs_rebind && image->info.resources.levels==desc.info.resources.levels &&
        (desc.type!=BindingType::Storage || ((image->backing.usage & vk::ImageUsageFlagBits::eStorage) &&
         image->info.resources.layers==desc.info.resources.layers && image->info.pitch==desc.info.pitch)) &&
        SameBacking(image->info,desc.info,true);
}
bool TextureCache::CanBorrowRetainedGuestImage(const ImageDesc& desc) {
 const auto id=m_scheduler.Context().RetainedGuestImageId(desc.info.data);
 std::scoped_lock lock(m_lock);
 return MatchesBorrowedGuestImage(id,desc);
}

void TextureCache::OffsetView(ImageDesc& desc, const Image& image) {
	// The descriptor's base level and layer are relative to its own data. When it resolves
	// into a larger image that starts before that data, offset them by where the data starts
	// in the final image (a position taken from an earlier candidate may no longer apply).
	// A smaller mip can also start at the image's own address (mips stored smallest first);
	// only a one-mip descriptor of a mip chain can be one (SubresourceOf needs both).
	if (desc.info.data.address != image.info.data.address ||
	    (desc.info.resources.levels == 1 && image.info.resources.levels > 1 &&
	     desc.info.extent != image.info.extent)) {
		if (const auto view = desc.info.SubresourceOf(image.info); view.mip >= 0) {
			desc.view_info.base_level += static_cast<uint32_t>(view.mip);
			desc.view_info.base_layer += static_cast<uint32_t>(view.layer);
		}
	}
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_format, FindImageMemo* memo, bool allow_guest_compute_reuse) {
 ImageId borrowed{};
 const auto& context=m_scheduler.Context();
 if(const auto owner=context.GuestComputeOwner()) {
  if(!desc.heap && !desc.info.HasMetadata()) borrowed=context.BorrowedGuestImage(desc.info.data,desc.type==BindingType::Storage);
  if(!borrowed && !owner->CanonicalAddress(desc.info.data.address,desc.info.data.size))
   throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=image_footprint_expansion");
 }
	// KYTY_TEX_INDEX_STATS: the whole call, and one clock read to subtract.
	struct Timer {
		std::chrono::steady_clock::time_point start;
		~Timer() {
			if (start != std::chrono::steady_clock::time_point {}) {
				const auto t1 = std::chrono::steady_clock::now();
				const auto t2 = std::chrono::steady_clock::now();
				PerfStats::Add(PerfStats::Counter::TiFind, 1);
				PerfStats::Add(PerfStats::Counter::TiFindNs, std::chrono::nanoseconds(t1 - start).count());
				PerfStats::Add(PerfStats::Counter::TiClockNs, std::chrono::nanoseconds(t2 - t1).count());
			}
		}
	} timer {PerfStats::TexIndexStatsEnabled() ? std::chrono::steady_clock::now()
	                                           : std::chrono::steady_clock::time_point {}};
	auto& command = m_scheduler.Current();
	if (command.IsInvalid()) {
		EXIT("TextureCache: image lookup requires a valid command buffer\n");
	}
	const auto memo_mode           = memo != nullptr ? FindImageMemoMode() : 0u;
	const auto metadata_base_layer = desc.view_info.base_layer;

	if (TcLockOrder()) [[unlikely]] {
		WaitAliasPublishes(desc.info.data);
	}
	// An upload reads guest memory without faulting on it: a freed image still being saved there must
	// land first. Without m_lock, which priority operations take.
	if (m_trapped_write_backs.load(std::memory_order_acquire) != 0) [[unlikely]] {
		if (const auto tick = WriteBackTick(desc.info.data.address, desc.info.data.size); tick != 0) {
			m_scheduler.Wait(tick);
			m_scheduler.WaitPriorityOperations(tick);
		}
	}
	ImageId result {};
	{
		std::scoped_lock lock {m_lock};
		bool             memo_hit = false;
		if (memo_mode != 0 && memo->id && memo->epoch == m_image_index_epoch) {
			const auto* kept = m_slot_images.try_get(memo->id);
			memo_hit         = kept != nullptr && kept->registered;
		}
		if (borrowed) {
			if(!MatchesBorrowedGuestImage(borrowed,desc))
				throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=borrowed_image_changed");
			result=borrowed; // Reuse the Vulkan contents without initializing from the stale backing.
		} else if (memo_hit && memo_mode == 1) {
			result = memo->id;
		} else {
			const auto kept_id = memo_hit ? memo->id : ImageId {};
			result = FindImageLocked(command, desc, exact_format, memo_mode != 0 ? memo : nullptr, allow_guest_compute_reuse);
			if (memo_hit && (kept_id != result || memo->id != result)) {
				EXIT("KYTY_FIND_IMAGE_MEMO=2: kept image %u, search gives %u (keepable %d) "
				     "addr=0x%010" PRIx64 " size=0x%" PRIx64 "\n",
				     static_cast<uint32_t>(kept_id.index), static_cast<uint32_t>(result.index),
				     memo->id ? 1 : 0, desc.info.data.address, desc.info.data.size);
			}
			if (!result) {
				return {};
			}
		}
		auto& image = m_slot_images[result];
		OffsetView(desc, image);
		if (desc.type == BindingType::DepthTarget && image.depth_id) {
			// The combined attachment already owns this stencil plane.
			desc.view_info.base_layer += image.stencil_subresources.base_layer;
			result                = image.depth_id;
			desc.view_info.format = m_slot_images[result].backing.format;
		}
		image.tick_accessed_last = m_gc_tick;
		TouchImage(image);
	}
	const auto clear = MaterializeColorClear(result, desc, metadata_base_layer);
	if (memo != nullptr) {
		memo->clear = clear;
	}
	if (desc.type == BindingType::VideoOut &&
	    desc.info.metadata.compression != VideoOutCompression::Uncompressed) {
		std::scoped_lock lock {m_lock};
		const auto& image = m_slot_images[result];
		const bool guest_dirty = image.IsBufferModified() || image.IsCpuDirty();
		const bool native_current =
		    (image.usage.render_target || image.IsGpuModified()) && !guest_dirty;
		if (!native_current) {
			EXIT("TextureCache: compressed video-out read requires clean native GPU "
			     "contents (addr=0x%016" PRIx64 " size=0x%016" PRIx64 " compression=%u "
			     "guest_dirty=%u gpu_modified=%u render_target=%u)\n",
			     image.info.data.address, image.info.data.size,
			     static_cast<unsigned>(desc.info.metadata.compression),
			     static_cast<unsigned>(guest_dirty),
			     static_cast<unsigned>(image.IsGpuModified()),
			     static_cast<unsigned>(image.usage.render_target));
		}
	}
	return result;
}

bool TextureCache::ReplayKeptFinds(std::span<const KeptFind> finds, uint64_t epoch, uint32_t& keep) {
	std::scoped_lock lock {m_lock};
	keep = 0;
	if (epoch != m_image_index_epoch) {
		return false;
	}
	for (const auto& find: finds) {
		const auto* image = m_slot_images.try_get(find.id);
		if (image == nullptr || !image->registered) {
			return false;
		}
	}
	for (uint32_t i = 0; i < finds.size(); i++) {
		auto& image              = m_slot_images[finds[i].id];
		image.tick_accessed_last = m_gc_tick;
		TouchImage(image);
		if (KeepColorClear(finds[i])) {
			keep |= 1u << i;
		}
	}
	return true;
}

bool TextureCache::ReplayKeptTexture(ImageId id, uint64_t epoch) {
	const KeptTexture kept {id, epoch};
	return ReplayKeptTextures({&kept, 1}) != 0;
}

uint64_t TextureCache::ReplayKeptTextures(std::span<const KeptTexture> kept) {
	if (TcLockOrder() || m_trapped_write_backs.load(std::memory_order_acquire) != 0) [[unlikely]] {
		return 0;
	}
	uint64_t         done = 0;
	std::scoped_lock lock {m_lock};
	for (size_t i = 0; i < kept.size(); i++) {
		if (kept[i].epoch != m_image_index_epoch) {
			continue;
		}
		auto* image = m_slot_images.try_get(kept[i].id);
		if (image == nullptr || !image->registered || image->depth_id) {
			continue;
		}
		image->tick_accessed_last = m_gc_tick;
		TouchImage(*image);
		done |= uint64_t {1} << i;
	}
	return done;
}

bool TextureCache::KeepColorClear(const KeptFind& find) {
	if (find.clear == nullptr) {
		return false;
	}
	const auto& kept = *find.clear;
	switch (kept.path) {
		case ColorClearResult::NoMeta: return true; // the description has no color metadata
		case ColorClearResult::NoRange:
		case ColorClearResult::NoMip:
		case ColorClearResult::SameCheck:
		case ColorClearResult::Checked: break;
		case ColorClearResult::Plain:
			if (!kept.quiet) return false;
			break;
		default: return false; // a clear, or metadata read after a GPU write: run again
	}
	// The same description sets the same metadata, and no surface metadata entry came back.
	const auto& metadata = find.desc->info.metadata;
	const auto& image    = m_slot_images[find.id];
	if (!SameMetadata(image.info.metadata, metadata) || m_surface_metas.contains(metadata.range.address)) {
		return false;
	}
	if (kept.path == ColorClearResult::NoRange || kept.path == ColorClearResult::NoMip ||
	    kept.path == ColorClearResult::Plain) {
		return true; // decided by the description alone; Plain by the bytes (KeptClearHolds)
	}
	// The check this description computes is the kept one while the epoch holds; it must still be
	// the stored one (another view of the image may have replaced it).
	return kept.check.epoch == m_buffer_cache.ColorMetadataEpoch() && image.color_clear_check == kept.check;
}

bool TextureCache::KeptClearHolds(const ColorClearResult& kept) {
	const bool plain = kept.path == ColorClearResult::Plain;
	if (!plain && kept.path != ColorClearResult::SameCheck && kept.path != ColorClearResult::Checked) {
		return true;
	}
	const auto& check = kept.check;
	if (m_buffer_cache.IsRegionGpuModified(check.address, check.stride * (check.count - 1) + check.size) == plain) {
		return false;
	}
	// The read finds the same code bytes, which decoded to no clear for this description.
	for (uint32_t slice = 0; plain && slice < check.count; slice++) {
		const auto address = check.address + check.stride * slice;
		uint8_t    code    = 0;
		GpuCapture::Touch(address, sizeof(code));
		if (!LibKernel::Memory::TryReadBacking(address, &code, sizeof(code)) ||
		    code != static_cast<uint8_t>(kept.codes >> (8u * slice))) {
			return false;
		}
	}
	return true;
}

void TextureCache::ReplayColorClear(const KeptFind& find, bool keep, ColorClearResult& result) {
	if (keep && KeptClearHolds(*find.clear)) {
		if (&result != find.clear) {
			result = *find.clear;
		}
		result.meta_changed = false;
		result.erased       = false;
		result.cleared      = false;
		result.kept         = true;
		if (result.path == ColorClearResult::Checked) {
			result.path = ColorClearResult::SameCheck; // the check is stored now
		}
		return;
	}
	result = MaterializeColorClear(find.id, *find.desc, find.metadata_base_layer);
}

uint32_t TextureCache::KeptColorClears(std::span<const KeptFind> finds) {
	uint32_t keep = 0;
	{
		std::scoped_lock lock {m_lock};
		for (uint32_t i = 0; i < finds.size(); i++) {
			const auto* image = m_slot_images.try_get(finds[i].id);
			if (image != nullptr && KeepColorClear(finds[i])) {
				keep |= 1u << i;
			}
		}
	}
	for (uint32_t i = 0; i < finds.size(); i++) {
		if ((keep & (1u << i)) != 0 && !KeptClearHolds(*finds[i].clear)) {
			keep &= ~(1u << i);
		}
	}
	return keep;
}

// KYTY_TC_LOCK_ORDER: BcAlias::Publish binds alias images for writing under m_lock, which waits
// for priority operations, and those deliver labels through m_lock. Wait first, without m_lock,
// for the publications over the description and its candidates: the only ranges Publish binds.
// None appears during the search (see BufferCache::WritePublishTick).
void TextureCache::WaitAliasPublishes(GuestRange range) {
	while (m_buffer_cache.WritePublishTick(0, UINT64_MAX) != 0) {
		uint64_t tick = 0;
		{
			std::scoped_lock lock {m_lock};
			auto       begin = range.address;
			auto       end   = range.End();
			const auto add   = [&](const GuestRange& data) {
				begin = std::min(begin, data.address);
				end   = std::max(end, data.End());
			};
			for (const auto id: FindImageCandidates(range.address, range.size)) {
				const auto& image = m_slot_images[id];
				add(image.info.data);
				// A search can resolve to the plane associated with a candidate.
				if (image.depth_id) {
					add(m_slot_images[image.depth_id].info.data);
				}
				// Replacing a depth candidate publishes its stencil planes (PublishStencil).
				for (const auto plane: image.stencil_ids) {
					add(m_slot_images[plane].info.data);
				}
			}
			tick = m_buffer_cache.WritePublishTick(begin, end - begin);
		}
		if (tick == 0) {
			return;
		}
		m_scheduler.WaitPriorityOperations(tick);
	}
}

uint32_t TextureCache::TextureAddrIndexMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<uint32_t>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_TEXTURE_ADDR_INDEX");
		return value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
	}));
}

bool TextureCache::IsStencilPlaneOf(const Image& image, const ImageDesc& desc) const {
	return (desc.type == BindingType::Texture || desc.type == BindingType::Storage) &&
	       image.depth_id && image.info.data == desc.info.data &&
	       m_slot_images[image.depth_id].info.samples == desc.info.samples &&
	       image.info.extent == desc.info.extent && image.info.type == desc.info.type &&
	       image.info.resources.levels >= desc.info.resources.levels &&
	       image.info.resources.layers >= desc.info.resources.layers &&
	       desc.info.bytes_per_block == 1 &&
	       desc.info.guest_format == Prospero::BufferFormat::k8UInt;
}

// Both tests of the candidate scan need the description's address. Images registered there are
// listed from its first page, in registration order, as in the candidate list, so the same walk
// over them gives the scan's result. Only valid when no candidate can BcAlias the description.
ImageId TextureCache::FindImageByAddress(const ImageDesc& desc, bool exact_format) const {
	const auto* bucket = m_image_page_table.Find(desc.info.data.address >> ImagePageTable::kPageBits);
	if (bucket == nullptr || !NoAliasPossible(desc.info)) {
		return {};
	}
	ImageId result {};
	for (const auto& entry: bucket->entries) {
		if (entry.address != desc.info.data.address) {
			continue;
		}
		const auto& image = m_slot_images[entry.id];
		if (IsStencilPlaneOf(image, desc)) {
			result = entry.id;
			break;
		}
		// Same test as FindImageLocked's candidate scan: equal mip counts only.
		if (image.info.resources.levels == desc.info.resources.levels &&
		    SameBacking(image.info, desc.info, exact_format)) {
			result = entry.id;
		}
	}
	// The scan's later steps (overlap merge, free, insert) need the candidates.
	if (!result) {
		return {};
	}
	const auto& resolved = m_slot_images[result];
	// Same refusal as FindImageLocked: a shader-converted color view never takes a depth image.
	const bool needs_color = resolved.info.IsDepth() &&
	                         Prospero::RemapTextureFormat(desc.info.guest_format) != desc.info.guest_format;
	if (!resolved.depth_id && (needs_color || (exact_format && resolved.info.pixel_format != desc.info.pixel_format) ||
	                           !resolved.info.resources.Contains(desc.info.resources))) {
		return {};
	}
	return result;
}

// The search of FindImage, under m_lock. Returns an empty id when an image heap must wait for
// another extent. memo (if any) is filled when the result may be kept, cleared otherwise.
ImageId TextureCache::FindImageLocked(CommandBuffer& command, ImageDesc& desc, bool exact_format,
                                      FindImageMemo* memo, bool allow_guest_compute_reuse) {
	ValidateImageDesc(desc);
	EXIT_IF(desc.info.data.Empty());
	if (allow_guest_compute_reuse && m_guest_compute_image_mirror.id) TryReuseGuestComputeImage(desc);
	if (desc.guest_sampled_snapshot && desc.type==BindingType::Texture && !desc.heap && !m_guest_sampled_images.empty())
		TryReuseGuestSampledImage(desc);

	const bool stats      = PerfStats::TexIndexStatsEnabled();
	const auto start      = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
	const auto index_mode = TextureAddrIndexMode();
	const auto indexed    = index_mode != 0 ? FindImageByAddress(desc, exact_format) : ImageId {};
	// KYTY_TEXTURE_ADDR_INDEX=2: the full search below decides; the address lookup must give its
	// image, and only for a search it may keep (else it skipped an alias, merge, free or insert).
	const auto verify = [&](ImageId found, bool kept) {
		if (index_mode != 2 || !indexed) {
			return;
		}
		PerfStats::Add(PerfStats::Counter::TiChecked, 1);
		if (found != indexed || !kept) {
			PerfStats::Add(PerfStats::Counter::TiDiffs, 1);
			static std::atomic<uint32_t> printed {0};
			if (printed.fetch_add(1, std::memory_order_relaxed) < 16) {
				std::printf("KYTY_TEXTURE_ADDR_INDEX=2: diff addr=0x%010" PRIx64 " size=0x%" PRIx64
				            " indexed=%u search=%u kept=%d\n",
				            desc.info.data.address, desc.info.data.size, static_cast<uint32_t>(indexed.index),
				            static_cast<uint32_t>(found.index), kept ? 1 : 0);
			}
		}
	};

	ImageId result {};
	bool    keepable = true;
	if (indexed && index_mode == 1) {
		result = indexed;
	} else {
		// Stays valid below: only FindImage (not reentrant, m_lock) rewrites cached lists.
		const auto& candidates =
		    FindImageCandidates(desc.info.data.address, desc.info.data.size);
		bool block_alias = false;
		bool any_alias   = false;

		for (const auto id: candidates) {
			const auto& image = m_slot_images[id];
			// Stencil descriptors name the associated plane; its depth owner supplies
			// the native image and the canonical guest tiling.
			if (IsStencilPlaneOf(image, desc)) {
				result = id;
				break;
			}
			// Even equal-sized allocations can place different mip chains within one tail tile.
			if (image.info.resources.levels == desc.info.resources.levels &&
			    SameBacking(image.info, desc.info, exact_format)) {
				result = id;
			} else if (BcAlias::Matches(desc.info, image.info)) {
				// SafeToDownload changes without an epoch bump: a possible alias is not kept.
				keepable  = false;
				any_alias = true;
				if (image.SafeToDownload()) {
					block_alias = true;
				}
			}
		}
		if (stats) [[unlikely]] {
			PerfStats::Add(PerfStats::Counter::TiCand, candidates.size());
			PerfStats::Add(PerfStats::Counter::TiCandSame,
			               static_cast<uint64_t>(std::ranges::count_if(candidates, [&](ImageId id) {
				               return m_slot_images[id].info.data.address == desc.info.data.address;
			               })));
			PerfStats::Add(PerfStats::Counter::TiAlias, any_alias ? 1 : 0);
		}

		if (!result) {
			keepable = false;
			// A larger array that starts at the description's address goes first: an older array may
			// hold the same bytes as a later layer.
			const auto starts_here = [&](ImageId id) {
				const auto& array = m_slot_images[id].info;
				return array.resources.layers > desc.info.resources.layers &&
				       desc.info.SubresourceOf(array) == ImageSubresource {0, 0};
			};
			Common::SmallVector<ImageId, 16> ordered;
			for (const bool first: {true, false}) {
				for (const auto id: candidates) {
					if (starts_here(id) == first) {
						ordered.push_back(id);
					}
				}
			}
			for (const auto candidate: ordered) {
				const auto& merged_info = result ? m_slot_images[result].info : desc.info;
				const auto  overlap     = ResolveOverlap(merged_info, desc.type, candidate, result,
				                                         exact_format, desc.heap);
				if (overlap.image) {
					result = overlap.image;
				}
			}
			// PS5: image heaps hold a descriptor per dynamic-resolution extent of a render target,
			// and only one extent at an address holds data, so heap lookups create no second one.
			if (!result && desc.heap &&
			    std::any_of(candidates.begin(), candidates.end(), [&](ImageId id) {
				    const auto* image = m_slot_images.try_get(id);
				    return image != nullptr && image->registered &&
					       image->heap_refs.load(std::memory_order_relaxed) != 0u &&
					       image->info.data.address == desc.info.data.address &&
					       image->info.type == desc.info.type &&
					       image->info.extent != desc.info.extent;
			    })) {
				if (memo != nullptr) {
					*memo = {};
				}
				verify({}, false);
				return {};
			}
		} else if (block_alias) {
			for (const auto candidate: candidates) {
				const auto& owner = m_slot_images[candidate];
				if (candidate != result && owner.registered && !owner.IsCpuDirty() &&
				    BcAlias::Matches(m_slot_images[result].info, owner.info)) {
					BcAlias::Resolve(*this, candidate, result);
				}
			}
		}

		if (result && !m_slot_images[result].depth_id) {
			auto& resolved = m_slot_images[result];
			// Shader-converted color views need their raw texels even when the guest
			// address also has a depth image whose sampling view would return depth.
			const bool needs_color = resolved.info.IsDepth() &&
			                         Prospero::RemapTextureFormat(desc.info.guest_format) !=
			                             desc.info.guest_format;
			if (needs_color || (exact_format && resolved.info.pixel_format != desc.info.pixel_format)) {
				result = {};
			} else if (!resolved.info.resources.Contains(desc.info.resources)) {
				if (OnlyLexicographicCover(resolved.info.resources, desc.info.resources)) {
					NoteContainmentDecision();
				}
				// The insert below starts from guest memory: publish the GPU bytes first.
				if (CanDownload(resolved)) {
					RefreshImage(result);
					if (resolved.SafeToDownload()) {
						(void)BcAlias::Publish(*this, resolved);
					}
					PublishStencil(resolved);
				}
				FreeImage(result);
				result = {};
			}
		}
		if (!result) {
			keepable       = false;
			result         = InsertImage(desc.info);
			auto& inserted = m_slot_images[result];
			if (m_buffer_cache.HasGpuDirtyBytes(inserted.info.data.address,
			                                    inserted.info.data.size)) {
				if (RefreshProf::Enabled()) [[unlikely]] {
					RefreshProf::NoteDirty(inserted, RefreshProf::NewGpu, inserted.info.data.address,
					                       inserted.info.data.size);
				}
				inserted.MarkBufferModified();
			}
			for (const auto id: candidates) {
				const auto* other = m_slot_images.try_get(id);
				if (other != nullptr && other->registered && other->guest_siblings &&
				    other->info.data == inserted.info.data) {
					inserted.guest_siblings = true;
					break;
				}
			}
			if (MsaaZeroInit() && inserted.info.samples > 1 && !inserted.info.IsDepth() &&
			    inserted.backing.image != nullptr && inserted.backing.layers != 0) {
				// Defines the native image only; guest bytes are untouched. ClearImage commits a
				// GPU write, which drops BufferModified (never uploaded for multisampled images).
				vk::ClearValue zero {};
				zero.color = vk::ClearColorValue {};
				ClearImage(command, result, inserted.backing.format,
				           {vk::ImageAspectFlagBits::eColor, 0, inserted.info.resources.levels, 0,
				            inserted.backing.layers},
				           zero);
			}
		}
	}
	if (ImageChurnOpt() == 2 && result && m_slot_images[result].guest_siblings) {
		VerifyGuestMirror(m_slot_images[result], "find");
	}
	if (memo != nullptr) {
		*memo = keepable ? FindImageMemo {result, m_image_index_epoch} : FindImageMemo {};
	}
	verify(result, keepable);
	if (stats) [[unlikely]] {
		using C              = PerfStats::Counter;
		const auto ns        = std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count();
		const bool answered  = indexed && index_mode == 1;
		const bool no_alias  = NoAliasPossible(desc.info);
		const auto* bucket   = m_image_page_table.Find(desc.info.data.address >> ImagePageTable::kPageBits);
		PerfStats::Add(C::TiFull, 1);
		PerfStats::Add(C::TiFullNs, ns);
		PerfStats::Add(C::TiAnswered, answered ? 1 : 0);
		PerfStats::Add(C::TiNoMemo, memo == nullptr ? 1 : 0);
		PerfStats::Add(C::TiKeepable, keepable && !answered ? 1 : 0);
		PerfStats::Add(C::TiProof, no_alias ? 1 : 0);
		PerfStats::Add(C::TiRemovable, keepable && no_alias ? 1 : 0);
		PerfStats::Add(C::TiRemovableNs, keepable && no_alias ? ns : 0);
		PerfStats::Add(C::TiBucket, bucket != nullptr ? bucket->entries.size() : 0);
	}
	return result;
}

void TextureCache::UpdateImage(ImageId id) {
	std::scoped_lock lock {m_lock};
	auto&            image = m_slot_images[id];
	TouchImage(image);
	RefreshImage(id);
}

ImageId TextureCache::FindImageFromRange(uint64_t address, uint64_t size, bool ensure_valid) {
	std::scoped_lock lock {m_lock};
	Common::SmallVector<ImageId, 4> matches;
	ForEachImageWithAddress(address, [&](ImageId id, Image& image) {
		const auto* owner = &image;
		if (ensure_valid && owner->depth_id) {
			owner = &m_slot_images[owner->depth_id];
		}
		if (ensure_valid && !owner->SafeToDownload()) {
			return;
		}
		matches.push_back(id);
	});
	ImageId selected {};
	if (matches.size() == 1) {
		selected = matches.front();
	} else {
		for (const auto id: matches) {
			const auto& image = m_slot_images[id];
			if (image.info.data.size == size) {
				selected = id;
				break;
			}
		}
	}
	if (selected && ensure_valid && m_slot_images[selected].depth_id) {
		selected = m_slot_images[selected].depth_id;
	}
	return selected;
}

vk::ImageView TextureCache::FindTexture(ImageId id, const ImageDesc& desc, vk::ImageView kept) {
	std::scoped_lock lock {m_lock};
	auto&            image = m_slot_images[id];
	if (GpuCapture::Recording()) {
		GpuCapture::Touch(image.info.data.address, image.info.data.size);
		GpuCapture::Touch(image.info.stencil.address, image.info.stencil.size);
		GpuCapture::Touch(image.info.metadata.range.address, image.info.metadata.range.size);
	}
	TouchImage(image);
	if (!image.registered || image.depth_id || image.binding.needs_rebind) {
		EXIT("TextureCache: texture requires rediscovery before final acquisition\n");
	}
	// Storage readback also queues the first GPU write since the CPU last wrote the image: an
	// image rewritten every frame would otherwise be downloaded at every GL2 writeback. GPU data
	// in the buffer cache over the whole image is not a CPU write. Read before RefreshImage
	// uploads the CPU write.
	const bool first_write =
	    WritesBackStorage(image.info) && (!image.IsGpuModified() || image.IsDefinitelyCpuDirty()) &&
	    !m_buffer_cache.HasOnlyGpuDirtyBytes(image.info.data.address, image.info.data.size);
	if (RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::NoteView(desc.view_info.base_level, desc.view_info.level_count,
		                      desc.view_info.base_layer, desc.view_info.layer_count, desc.view_info.min_lod);
	}
	RefreshImage(id, desc.type == BindingType::Texture ? &desc.view_info : nullptr,
	             desc.guest_sampled_snapshot && desc.type==BindingType::Texture && !desc.heap && desc.info.data==image.info.data);
	if (RefreshProf::Enabled()) [[unlikely]] {
		RefreshProf::ClearView();
	}
	if (image.info.HasSeparateStencil() && desc.info.data.address >= image.info.stencil.address &&
	    desc.info.data.End() <= image.info.stencil.End()) {
		if (const auto stencil_id = FindStencilPlane(image, image.info.stencil)) {
			RefreshImage(stencil_id);
		}
	}
	switch (desc.type) {
		case BindingType::Texture: break;
		case BindingType::Storage:
			CommitGpuWrite(image, desc.view_info.base_level, desc.view_info.level_count,
			               AllLayers(image, desc.view_info.base_layer, desc.view_info.layer_count));
			TrackImageDownload(id, image);
			if (first_write) {
				m_download_images.insert(id);
			}
			break;
		default: EXIT("TextureCache: invalid texture binding\n");
	}
	return kept ? kept : image.FindView(desc.view_info);
}

vk::ImageView TextureCache::FindFirstSampleTexture(ImageId id, const ImageDesc& desc) {
	(void)FindTexture(id, desc);
	std::scoped_lock lock {m_lock};
	if (const auto companion = m_slot_images[id].first_sample_id) {
		const auto& source_info    = m_slot_images[id].info;
		const auto& companion_info = m_slot_images[companion].info;
		if (companion_info.pixel_format != source_info.pixel_format ||
		    companion_info.extent != source_info.extent) {
			ReleaseFirstSample(m_slot_images[id]);
		}
	}
	if (!m_slot_images[id].first_sample_id) {
		auto info                         = m_slot_images[id].info;
		info.samples                      = 1;
		info.metadata                     = {};
		const auto companion              = m_slot_images.insert(m_graphics, m_scheduler, info);
		m_slot_images[id].first_sample_id = companion;
		m_total_used_memory +=
		    m_slot_images[companion].AccountedSize() / m_slot_images[id].info.samples;
	}
	auto& source    = m_slot_images[id];
	auto& companion = m_slot_images[source.first_sample_id];
	m_blit_helper.CopyFirstSample(source, companion, desc.view_info.base_layer,
	                              desc.view_info.layer_count);
	return companion.FindView(desc.view_info);
}

vk::ImageView TextureCache::FindRenderTarget(ImageId id, const ImageDesc& desc) {
	std::scoped_lock lock {m_lock};
	auto&            image = m_slot_images[id];
	if (!image.registered || image.depth_id || image.binding.needs_rebind) {
		EXIT("TextureCache: color target requires rediscovery before final acquisition\n");
	}
	if (GpuCapture::Recording()) {
		GpuCapture::Touch(image.info.data.address, image.info.data.size, GpuCapture::Out::Color);
		GpuCapture::Touch(image.info.metadata.range.address, image.info.metadata.range.size);
	}
	TouchImage(image);
	image.usage.render_target = true;
	RefreshImage(id);
	CommitGpuWrite(image, desc.view_info.base_level, desc.view_info.level_count,
	               AllLayers(image, desc.view_info.base_layer, desc.view_info.layer_count));
	TrackImageDownload(id, image);
	return image.FindView(desc.view_info);
}

vk::ImageView TextureCache::FindDepthTarget(ImageId id, const ImageDesc& desc, bool written, bool stencil_written) {
	std::scoped_lock lock {m_lock};
	auto&            image = m_slot_images[id];
	if (!image.registered || image.depth_id || image.binding.needs_rebind) {
		EXIT("TextureCache: depth target requires rediscovery before final acquisition\n");
	}
	if (GpuCapture::Recording()) {
		GpuCapture::Touch(image.info.data.address, image.info.data.size);
		GpuCapture::Touch(desc.info.stencil.address, desc.info.stencil.size);
		GpuCapture::Touch(image.info.metadata.range.address, image.info.metadata.range.size);
	}
	TouchImage(image);
	if (desc.info.HasSeparateStencil()) {
		const auto layers = image.info.resources.layers;
		EXIT_IF(layers == 0 || image.info.data.size % layers != 0 ||
		        desc.info.data.address < image.info.data.address);
		const auto slice_size = image.info.data.size / layers;
		const auto offset     = desc.info.data.address - image.info.data.address;
		EXIT_IF(slice_size == 0 || offset % slice_size != 0 || offset / slice_size >= layers ||
		        desc.info.resources.layers > layers - offset / slice_size);
		image.stencil_subresources = {0, desc.info.resources.levels,
		                             static_cast<uint32_t>(offset / slice_size),
		                             desc.info.resources.layers};
	}
	if (desc.info.pixel_format == image.info.pixel_format) {
		image.info.stencil = desc.info.stencil;
	}
	image.info.metadata = desc.info.metadata;
	if (desc.info.HasMetadata()) {
		const auto [metadata, inserted] = m_surface_metas.try_emplace(desc.info.metadata.range.address);
		metadata->second.size=std::max(metadata->second.size,desc.info.metadata.range.size);
		metadata->second.kind=inserted || metadata->second.kind==desc.info.metadata.kind ? desc.info.metadata.kind : ImageMetadataKind::None;
		// Key by the native image base; a layered binding may start at a later slice. Clear state
		// kept for another surface does not carry over when this HTile changes surfaces.
		if (inserted || metadata->second.depth_address != image.info.data.address) {
			metadata->second.clear_mask.reset();
			if (image.info.htile_initial_clear) {
				metadata->second.clear_mask.set();
			}
			// Freed while idle and back with nothing written to its HTile since: not a new surface.
			const auto evicted = m_evicted_clears.find(desc.info.metadata.range.address);
			if (evicted != m_evicted_clears.end() && evicted->second.depth == image.info.data &&
			    evicted->second.htile == desc.info.metadata.range) {
				metadata->second.clear_mask = evicted->second.clear_mask;
			}
			metadata->second.depth_address = image.info.data.address;
		}
		EraseEvictedClears(desc.info.metadata.range);
	}
	RefreshImage(id);
	if (written) CommitGpuWrite(image);
	if (image.info.HasSeparateStencil()) {
		if (desc.info.HasSeparateStencil()) {
			const auto stencil_id = AssociateStencil(id, desc.info.stencil);
			RefreshImage(stencil_id);
			// Biased memory publishes the stencil plane from its own draw lease (DownloadGuestDraw).
			if (Common::GuestMemory::base != 0) {
				TrackImage(stencil_id);
				if (stencil_written) CommitGpuWrite(m_slot_images[stencil_id]);
				if (stencil_written && RefreshProf::Enabled()) [[unlikely]] m_slot_images[stencil_id].stencil_writes |= RefreshProf::t_draw_stencil;
			}
		} else {
			const auto plane = FindStencilPlane(image, desc.info.stencil);
			if (plane) RefreshImage(plane);
		}
	}
	return image.FindView(desc.view_info);
}

void TextureCache::MarkGpuWritten(ImageId id, const ImageSubresourceRange* written) {
	std::scoped_lock lock {m_lock};
	auto&            image = m_slot_images[id];
	if (!image.registered || image.depth_id) {
		EXIT("TextureCache: cannot mark an unavailable image GPU-written\n");
	}
	if (written != nullptr) {
		RefreshImage(id);
		CommitGpuWrite(image, written->base_level, written->level_count,
		               AllLayers(image, written->base_layer, written->layer_count));
		return;
	}
	TrackImage(id);
	CommitGpuWrite(image);
	if (image.info.HasSeparateStencil()) {
		const auto stencil_id = AssociateStencil(id, image.info.stencil);
		TrackImage(stencil_id);
		CommitGpuWrite(m_slot_images[stencil_id]);
	}
}

bool TextureCache::KeepBeside(Image& cached, const ImageInfo& requested, BindingType binding) {
	// Both images then hold the guest bytes: the old copy over a fresh upload rewrote them.
	constexpr uint64_t MaxSiblingBytes = 64 * 1024;
	if (ImageChurnOpt() == 0 || binding != BindingType::Texture || requested.data != cached.info.data ||
	    requested.resources != cached.info.resources || requested.data.size > MaxSiblingBytes ||
	    cached.IsGpuModified() || cached.IsBufferModified() || cached.depth_id ||
	    !cached.stencil_ids.empty() || requested.samples != 1 || cached.info.samples != 1 ||
	    cached.backing.samples != 1 || requested.HasStencil() || cached.info.HasStencil() ||
	    requested.HasMetadata() || cached.info.metadata.kind != ImageMetadataKind::None ||
	    requested.metadata.compression != VideoOutCompression::Uncompressed ||
	    cached.info.metadata.compression != VideoOutCompression::Uncompressed) {
		return false;
	}
	if (ImageChurnOpt() == 2) {
		VerifyGuestMirror(cached, "keep");
	}
	cached.guest_siblings = true;
	return true;
}

void TextureCache::DropGuestSiblings(Image& image) {
	if (!image.guest_siblings) {
		return;
	}
	image.guest_siblings = false;
	for (const auto id: FindImagesInRegion(image.info.data.address, image.info.data.size)) {
		auto& sibling = m_slot_images[id];
		if (&sibling != &image && sibling.registered && sibling.guest_siblings &&
		    sibling.info.data == image.info.data) {
			sibling.binding.needs_rebind |= sibling.binding.is_bound || sibling.binding.is_target;
			FreeImage(id);
		}
	}
}

void TextureCache::VerifyGuestMirror(Image& image, const char* where) {
	// KYTY_FEX_FIXTURE_ALIAS_READ: this diagnostic reads the backing raw, reserves the download ring under m_lock and schedules P.
	if (Common::GuestMemory::AliasReadFixture()) {
		return;
	}
	static std::atomic<uint64_t> checked {0}, mismatched {0}, skipped {0};
	// Only an image that claims to hold the guest bytes now (no pending refresh) is compared.
	if (image.IsCpuDirty() || image.IsBufferModified() || image.IsGpuModified() ||
	    !CanDownload(image)) {
		skipped.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	const auto range    = image.info.data;
	auto&      download = m_buffer_cache.GetUtilityBuffer(MemoryUsage::Download);
	auto [mapped, offset] =
	    download.Map(range.size, std::max<uint64_t>(image.info.bytes_per_block, 4));
	std::vector<uint8_t> guest(range.size);
	if (mapped == nullptr || !LibKernel::Memory::TryReadBacking(range.address, guest.data(), range.size)) {
		skipped.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	download.Commit();
	// Bytes the native image does not cover (padding) read back as the guest's; the first byte
	// (always covered) starts inverted, so a readback that writes nothing mismatches.
	std::memcpy(mapped, guest.data(), range.size);
	static_cast<uint8_t*>(mapped)[0] ^= 0xffu;
	download.Flush(offset, range.size);
	m_scheduler.EndRendering();
	DownloadImage(image, download, offset, range.size, image.info.resources.levels);
	vk::BufferMemoryBarrier barrier {};
	barrier.srcAccessMask       = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eTransferWrite |
	                              vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask       = vk::AccessFlagBits::eHostRead;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = download.Handle();
	barrier.offset              = offset;
	barrier.size                = range.size;
	m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                                               vk::PipelineStageFlagBits::eHost, {}, 0, nullptr,
	                                               1, &barrier, 0, nullptr);
	const auto& info = image.info;
	m_scheduler.DeferPriorityOperation([&download, mapped, offset, range, where, guest = std::move(guest),
	                                    w = info.extent.width, h = info.extent.height,
	                                    type = static_cast<uint32_t>(info.type),
	                                    format = static_cast<uint32_t>(info.pixel_format)] {
		download.Invalidate(offset, range.size);
		const auto n = checked.fetch_add(1, std::memory_order_relaxed) + 1;
		if (std::memcmp(mapped, guest.data(), range.size) != 0) {
			const auto bad = mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
			LOGF_COLOR(Log::Color::BrightRed,
			           "KYTY_IMAGE_CHURN_OPT=2 mismatch (%s) addr=0x%010" PRIx64 " size=%" PRIu64
			           " %ux%u type=%u vk=%u: %" PRIu64 " of %" PRIu64 "\n",
			           where, range.address, range.size, w, h, type, format, bad, n);
		}
		if ((n & (n - 1)) == 0) {
			LOGF("KYTY_IMAGE_CHURN_OPT=2: %" PRIu64 " checked, %" PRIu64 " mismatches, %" PRIu64
			     " skipped\n",
			     n, mismatched.load(std::memory_order_relaxed), skipped.load(std::memory_order_relaxed));
		}
	});
}

void TextureCache::CommitGpuWrite(Image& image, uint32_t base_level, uint32_t level_count,
                                  bool all_layers) {
	if (!image.depth_id && image.backing.image == nullptr) {
		EXIT("TextureCache: GPU writes require a native image or stencil association\n");
	}
	const bool was_gpu_modified = image.IsGpuModified();
	DropGuestSiblings(image);
	image.ClearBufferModified();
	image.RefreshComplete();
	image.MarkGpuModified(StampGpuWrites());
	if (OverlapWriteOrder()) {
		image.StampLevels(was_gpu_modified, base_level, level_count, all_layers);
	}
}

bool TextureCache::ClearImageFromBuffer(CommandBuffer& command, uint64_t address, uint64_t size,
                                        uint32_t packed_clear, bool* idle) {
	if (command.IsInvalid() || !GuestRange {address, size}.Valid()) {
		EXIT("TextureCache: invalid image clear\n");
	}
	std::scoped_lock      lock {m_lock};
	ImageId               selected {};
	ImageId               stencil_id {};
	vk::ImageAspectFlags  aspect {};
	ImageSubresourceRange subresources;
	Common::SmallVector<ImageId, 8> image_ids;
	ForEachImageInRegion(address, size, [&](ImageId id, Image&) { image_ids.push_back(id); });
	for (const auto id: image_ids) {
		const auto&          owner = m_slot_images[id];
		vk::ImageAspectFlags candidate {};
		ImageId              candidate_id = id;
		ImageSubresourceRange candidate_subresources {
		    0, owner.info.resources.levels, 0, owner.info.TransferLayers()};
		if (owner.depth_id && owner.info.data.address == address &&
		    owner.info.data.size == size) {
			candidate              = vk::ImageAspectFlagBits::eStencil;
			candidate_id           = owner.depth_id;
			candidate_subresources = owner.stencil_subresources;
			const auto& depth      = m_slot_images[candidate_id];
			if (depth.backing.image == nullptr || !depth.info.HasStencil()) {
				continue;
			}
		} else if (!owner.depth_id && owner.info.data.address == address &&
		           owner.info.data.size == size) {
			candidate = DataAspect(owner.info.pixel_format);
		}
		if (!candidate) {
			continue;
		}
		if (selected && (selected != candidate_id || subresources != candidate_subresources)) {
			return false;
		}
		selected     = candidate_id;
		stencil_id   = owner.depth_id ? id : ImageId {};
		aspect       = candidate;
		subresources = candidate_subresources;
	}
	if (!selected) {
		return false;
	}
	auto&          image = m_slot_images[selected];
	vk::ClearValue clear {};
	if (aspect == vk::ImageAspectFlagBits::eColor) {
		if (!DecodeColorDwordFill(image.info.pixel_format, packed_clear, clear.color)) {
			return false;
		}
	} else {
		if (image.info.pixel_format == vk::Format::eD16Unorm && !m_fill_clear_d16) {
			return false;
		}
		uint8_t stencil_clear = 0;
		if ((aspect == vk::ImageAspectFlagBits::eDepth &&
		     !DecodePackedDepthClear(image.info.pixel_format, packed_clear, clear.depthStencil.depth)) ||
		    (aspect == vk::ImageAspectFlagBits::eStencil &&
		     !DecodePackedStencilClear(packed_clear, stencil_clear))) {
			return false;
		}
		if (aspect == vk::ImageAspectFlagBits::eDepth) {
			clear.depthStencil.depth = HostDepthClear(image.backing.format, clear.depthStencil.depth);
		}
		clear.depthStencil.stencil = stencil_clear;
	}
	ClearImage(command, selected, image.backing.format,
	           {aspect, subresources.base_level, subresources.level_count,
	            subresources.base_layer, subresources.layer_count}, clear);
	if (idle != nullptr) {
		*idle = m_gc_tick - image.tick_accessed_last > 1;
	}
	if (stencil_id) {
		TrackImage(stencil_id);
		CommitGpuWrite(m_slot_images[stencil_id]);
	}
	return true;
}

void TextureCache::ClearImage(CommandBuffer& command, ImageId id, vk::Format format,
                              const vk::ImageSubresourceRange& range, const vk::ClearValue& clear) {
	auto& image = m_slot_images[id];
	const auto aspects = ImageAspectMask(image.backing.format);
	EXIT_IF(command.IsInvalid() || image.depth_id);
	// The base mip is validated before it is used as a shift or subtracted from the level count.
	const bool base_mip_valid = range.baseMipLevel < image.info.resources.levels;
	const auto layers         = image.info.IsVolume() && base_mip_valid
	                                ? std::max(image.info.extent.depth >> range.baseMipLevel, 1u)
	                                : image.backing.layers;
	if (!base_mip_valid || !range.aspectMask || range.levelCount == 0 ||
	    range.levelCount > image.info.resources.levels - range.baseMipLevel ||
	    range.layerCount == 0 || range.baseArrayLayer >= layers ||
	    range.layerCount > layers - range.baseArrayLayer ||
	    (range.aspectMask & aspects) != range.aspectMask) {
		// Skip a clear outside the image instead of aborting; log the first ones for diagnosis.
		static std::atomic<uint32_t> logged_skips {0};
		if (logged_skips.fetch_add(1, std::memory_order_relaxed) < 32) {
			const auto message = fmt::format(
			    "TextureCache: skipped out-of-range clear: aspect=0x{:x}/0x{:x} levels={}+{}/{} "
			    "layers={}+{}/{} backing_layers={} volume={} depth={} stencil={} format={} "
			    "extent={}x{}x{} samples={} addr=0x{:x} size=0x{:x}\n",
			    static_cast<uint32_t>(range.aspectMask), static_cast<uint32_t>(aspects),
			    range.baseMipLevel, range.levelCount, image.info.resources.levels,
			    range.baseArrayLayer, range.layerCount, layers, image.backing.layers,
			    image.info.IsVolume(), image.info.IsDepth(), image.info.HasStencil(),
			    static_cast<int>(image.backing.format), image.info.extent.width,
			    image.info.extent.height, image.info.extent.depth, image.info.samples,
			    image.info.data.address, image.info.data.size);
			LOGF_COLOR(Log::Color::BrightYellow, "%s", message.c_str());
			std::fputs(message.c_str(), stderr);
		}
		return;
	}
	const bool full_subresources = range.baseMipLevel == 0 &&
	                               range.levelCount == image.info.resources.levels &&
	                               range.baseArrayLayer == 0 && range.layerCount == layers;
	const bool full_image = range.aspectMask == aspects && full_subresources;
	// A guest upload writes only the data aspect (the depth plane of a depth/stencil image); a clear
	// of that aspect over every level and layer replaces all it would write, so it is skipped.
	const bool replaces_upload = m_depth_clear_skip_upload && full_subresources &&
	                             image.info.IsDepth() &&
	                             (range.aspectMask & DataAspect(image.info.pixel_format));
	TrackImage(id);
	if (!full_image && !replaces_upload && (image.IsBufferModified() || image.IsCpuDirty())) {
		InitializeImage(id);
		if (image.info.samples == 1 && (image.IsBufferModified() || image.IsCpuDirty())) {
			EXIT("TextureCache: image clear retained guest ownership\n");
		}
	}
	if (image.info.HasSeparateStencil() && (range.aspectMask & vk::ImageAspectFlagBits::eStencil)) {
		const auto stencil_id = AssociateStencil(id, image.info.stencil);
		if (!full_subresources) {
			RefreshImage(stencil_id);
		} else {
			TrackImage(stencil_id);
			CommitGpuWrite(m_slot_images[stencil_id]);
		}
	}
	command.EndRendering();
	// Transfer clears use the backing format; aliased clears must encode through their view.
	if (format != image.backing.format || (image.info.IsVolume() && !full_image)) {
		EXIT_NOT_IMPLEMENTED(range.aspectMask != vk::ImageAspectFlagBits::eColor ||
		                     range.levelCount != 1);
		BeginColorRendering(image, format, range.baseMipLevel, range.baseArrayLayer, range.layerCount, &clear, command.Handle());
		command.Handle().endRendering();
		CommitGpuWrite(image, range.baseMipLevel, range.levelCount,
		               AllLayers(image, range.baseArrayLayer, range.layerCount));
		return;
	}
	// A depth/stencil clear as a rendering load op leaves the image in the attachment layout:
	// no TRANSFER_DST round trip before the next depth pass.
	const auto& limits = m_graphics.GetPhysicalDeviceProperties().limits;
	if (ImageChurnOpt() != 0 && range.aspectMask != vk::ImageAspectFlagBits::eColor &&
	    range.levelCount == 1 && !image.info.IsVolume() &&
	    (image.backing.usage & vk::ImageUsageFlagBits::eDepthStencilAttachment) &&
	    range.layerCount <= limits.maxFramebufferLayers &&
	    std::max(image.info.extent.width >> range.baseMipLevel, 1u) <= limits.maxFramebufferWidth &&
	    std::max(image.info.extent.height >> range.baseMipLevel, 1u) <= limits.maxFramebufferHeight) {
		ImageViewInfo view {};
		view.format      = image.backing.format;
		view.type        = range.layerCount == 1 ? vk::ImageViewType::e2D : vk::ImageViewType::e2DArray;
		view.aspect      = aspects;
		view.base_level  = range.baseMipLevel;
		view.base_layer  = range.baseArrayLayer;
		view.layer_count = range.layerCount;
		view.usage       = vk::ImageUsageFlagBits::eDepthStencilAttachment;
		image.Transit(vk::ImageLayout::eDepthStencilAttachmentOptimal,
		              vk::AccessFlagBits2::eDepthStencilAttachmentRead |
		                  vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
		              {}, command.Handle());
		vk::RenderingAttachmentInfo attachments[2] {};
		for (uint32_t i = 0; i < 2; i++) {
			const auto aspect          = i == 0 ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eStencil;
			attachments[i].imageView   = image.FindView(view);
			attachments[i].imageLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
			attachments[i].loadOp      = (range.aspectMask & aspect) ? vk::AttachmentLoadOp::eClear
			                                                         : vk::AttachmentLoadOp::eLoad;
			attachments[i].storeOp     = vk::AttachmentStoreOp::eStore;
			attachments[i].clearValue  = clear;
		}
		vk::RenderingInfo rendering {};
		rendering.renderArea.extent = {std::max(image.info.extent.width >> range.baseMipLevel, 1u),
		                               std::max(image.info.extent.height >> range.baseMipLevel, 1u)};
		rendering.layerCount         = range.layerCount;
		rendering.pDepthAttachment   = (aspects & vk::ImageAspectFlagBits::eDepth) ? &attachments[0] : nullptr;
		rendering.pStencilAttachment = (aspects & vk::ImageAspectFlagBits::eStencil) ? &attachments[1] : nullptr;
		command.Handle().beginRendering(&rendering);
		command.Handle().endRendering();
		CommitGpuWrite(image, range.baseMipLevel, range.levelCount,
		               AllLayers(image, range.baseArrayLayer, range.layerCount));
		return;
	}
	image.Transit(vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite, {},
	              command.Handle());
	auto native_range = range;
	if (image.info.IsVolume()) {
		native_range.baseArrayLayer = 0;
		native_range.layerCount     = 1;
	}
	if (range.aspectMask == vk::ImageAspectFlagBits::eColor) {
		command.Handle().clearColorImage(image.backing.image, vk::ImageLayout::eTransferDstOptimal,
		                                 &clear.color, 1, &native_range);
	} else {
		command.Handle().clearDepthStencilImage(image.backing.image,
		                                        vk::ImageLayout::eTransferDstOptimal,
		                                        &clear.depthStencil, 1, &native_range);
	}
	CommitGpuWrite(image, range.baseMipLevel, range.levelCount,
	               AllLayers(image, range.baseArrayLayer, range.layerCount));
}

vk::Rect2D TextureCache::BeginColorRendering(Image& image, vk::Format format, uint32_t level,
                                             uint32_t layer, uint32_t layers,
                                             const vk::ClearValue* clear,
                                             vk::CommandBuffer     command) {
	ImageViewInfo view {};
	view.format      = format;
	view.type        = layers == 1 ? vk::ImageViewType::e2D : vk::ImageViewType::e2DArray;
	view.base_level  = level;
	view.base_layer  = layer;
	view.layer_count = layers;
	view.usage       = vk::ImageUsageFlagBits::eColorAttachment;
	image.Transit(vk::ImageLayout::eColorAttachmentOptimal,
	              vk::AccessFlagBits2::eColorAttachmentRead |
	                  vk::AccessFlagBits2::eColorAttachmentWrite,
	              {}, command);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = image.FindView(view);
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	if (clear != nullptr) {
		attachment.loadOp     = vk::AttachmentLoadOp::eClear;
		attachment.clearValue = *clear;
	}
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = {std::max(image.info.extent.width >> level, 1u),
	                                  std::max(image.info.extent.height >> level, 1u)};
	rendering.layerCount           = layers;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	return rendering.renderArea;
}

void TextureCache::DownloadDepth(Image& image, Buffer& destination, uint64_t destination_offset) {
	const auto&    info             = image.info;
	const auto     layers           = info.resources.layers;
	const auto     full_slice_size  = info.LinearLayout().slice_stride;
	const auto     transfer_bytes   = DepthStencilTransferBytes(info.pixel_format);
	const uint64_t texels_per_slice = static_cast<uint64_t>(info.pitch) * info.extent.height;
	EXIT_NOT_IMPLEMENTED(transfer_bytes == 0 || texels_per_slice > UINT32_MAX ||
	                     texels_per_slice > UINT64_MAX / transfer_bytes ||
	                     texels_per_slice > UINT64_MAX / info.bytes_per_block);
	const uint64_t transfer_slice = texels_per_slice * transfer_bytes;
	const uint64_t guest_slice    = texels_per_slice * info.bytes_per_block;
	EXIT_NOT_IMPLEMENTED(transfer_slice > UINT64_MAX / layers);
	const uint64_t transfer_size = transfer_slice * layers;
	if (transfer_bytes == info.bytes_per_block) {
		if (!info.IsTiled()) {
			const auto copies = info.BufferCopies(destination_offset);
			image.Download(copies, destination.Handle(), destination_offset, info.data.size);
		} else {
			const auto copies = info.BufferCopies();
			m_tiler.TileImage(image, copies, destination.Handle(), destination_offset,
			                  info.data.size);
		}
		return;
	}
	// The D16 conversion below reads level 0 of each slice only.
	EXIT_NOT_IMPLEMENTED(info.bytes_per_block != sizeof(uint16_t) ||
	                     transfer_bytes != sizeof(uint32_t) || guest_slice > full_slice_size);
	const std::array copies {vk::BufferImageCopy {0,
	                                              info.pitch,
	                                              info.extent.height,
	                                              {vk::ImageAspectFlagBits::eDepth, 0, 0, layers},
	                                              {},
	                                              info.extent}};
	auto host_linear = m_tiler.GetScratchBuffer(transfer_size);
	image.Download(copies, host_linear.buffer, 0, host_linear.size);
	const bool tiled        = info.IsTiled();
	auto guest_linear = tiled ? m_tiler.GetScratchBuffer(info.LinearSize(), host_linear.buffer)
	                          : TileManager::Result {destination.Handle(), destination_offset,
	                                                 destination.Size() - destination_offset};
	m_tiler.ConvertD16(host_linear, guest_linear, TileManager::D16Direction::Demote,
	                   DepthAspectTransferFormat(info.pixel_format) == vk::Format::eD32Sfloat,
	                   {.width               = info.extent.width,
	                    .height              = info.extent.height,
	                    .layers              = layers,
	                    .source_row_stride   = static_cast<uint64_t>(info.pitch) * sizeof(uint32_t),
	                    .target_row_stride   = static_cast<uint64_t>(info.pitch) * sizeof(uint16_t),
	                    .source_slice_stride = transfer_slice,
	                    .target_slice_stride = full_slice_size});
	if (tiled) {
		m_tiler.Tile(guest_linear.buffer, guest_linear.offset, guest_linear.size,
		             destination.Handle(), destination_offset, info.data.size, info);
	}
}

bool TextureCache::CanDownloadStencil(const Image& plane) const {
	const auto& depth = m_slot_images[plane.depth_id];
	// Multisampled or compressed stencil is never uploaded either (RefreshImage).
	return depth.info.samples == 1 && !depth.info.metadata.stencil_compressed &&
	       depth.backing.image != nullptr && plane.info.resources.layers != 0 &&
	       plane.info.data.size % plane.info.resources.layers == 0 && plane.info.LinearSize() != 0;
}

void TextureCache::DownloadStencil(Image& plane, Buffer& destination, uint64_t destination_offset,const char* cpu_access) {
	// Reverse of UploadImage for a stencil association: the depth owner holds the aspect.
	const auto& info  = plane.info;
	auto&       depth = m_slot_images[plane.depth_id];
	auto        copies = info.BufferCopies(info.IsTiled() ? 0 : destination_offset);
	for (auto& copy: copies) {
		copy.imageSubresource.baseArrayLayer += plane.stencil_subresources.base_layer;
	}
	if (!info.IsTiled()) {
		depth.Download(copies, destination.Handle(), destination_offset, info.data.size);
		return;
	}
	const auto linear = m_tiler.GetScratchBuffer(info.LinearSize());
	depth.Download(copies, linear.buffer, 0, linear.size);
	m_tiler.Tile(linear.buffer, 0, linear.size, destination.Handle(), destination_offset,
	             info.data.size, info);
}

void TextureCache::DownloadImage(Image& image, Buffer& destination, uint64_t destination_offset,
                                 uint64_t destination_size, uint32_t levels,const char* cpu_access,uint32_t first_level) {
	const auto& info = image.info;
	EXIT_IF(first_level>=info.resources.levels || (first_level!=0 && !info.IsTiled()));
	if (UploadBinding(image) == BindingType::DepthTarget) {
		EXIT_IF(destination_size != image.info.data.size || levels != image.info.resources.levels);
		DownloadDepth(image, destination, destination_offset);
		return;
	}

	const auto  transform = info.GetColorTransform();
	if (info.IsTiled()) {
		const auto copies = info.BufferCopies(0, levels, first_level);
		m_tiler.TileImage(image, copies, destination.Handle(), destination_offset, destination_size,
		                  levels, first_level);
	} else if (transform != ColorTransform::None) {
		auto       linear = m_tiler.GetScratchBuffer(destination_size);
		const auto copies = info.BufferCopies(0, levels);
		image.Download(copies, linear.buffer, 0, linear.size);
		m_tiler.TransformColor(linear, {destination.Handle(), destination_offset, destination_size},
		                       transform, false);
	} else {
		const auto copies = info.BufferCopies(destination_offset, levels);
		image.Download(copies, destination.Handle(), destination_offset, destination_size);
	}
}

bool BufferCache::SynchronizeBufferFromImage(Buffer& buffer, ImageId selected) {
	if (!selected) {
		return false;
	}

	std::scoped_lock lock {m_texture_cache.m_lock};
	auto& image = m_texture_cache.m_slot_images[selected];
	// The GPU thread owns image retirement; CPU invalidation can dirty this image after lookup.
	if (!image.SafeToDownload()) {
		return false;
	}
	if (!buffer.IsInBounds(image.info.data.address, 1)) {
		return false;
	}
	const auto buf_offset = buffer.Offset(image.info.data.address);
	const auto available  = buffer.Size() - buf_offset;
	uint32_t   levels     = 0;
	uint64_t   copy_size  = 0;
	if (buffer.IsInBounds(image.info.data.address, image.info.data.size)) {
		levels    = image.info.resources.levels;
		copy_size = image.info.data.size;
	} else if (image.info.IsVolume() || image.info.resources.layers > 1) {
		// Array and volume slices are strided across the full mip chain.
		return false;
	} else {
		for (; levels < image.info.resources.levels; ++levels) {
			const auto& mip = image.info.mip_layout[levels];
			if (mip.size == 0 || mip.offset > available || mip.size > available - mip.offset) {
				break;
			}
			copy_size = std::max(copy_size, mip.offset + mip.size);
		}
	}
	if (copy_size == 0) {
		return false;
	}
	if (!m_texture_cache.CanDownload(image) ||
	    (TextureCache::UploadBinding(image) == TextureCache::BindingType::DepthTarget &&
	     copy_size != image.info.data.size)) {
		return false;
	}
	ForgetColorMetadataChecks(image.info.data.address, copy_size);
	m_texture_cache.DownloadImage(image, buffer, buf_offset, copy_size, levels);
	NoteTouch(image.info.data.address, copy_size); // may reach past the binding that asked for it
	// The copy moves the image's GPU-written bytes into the buffer, recorded now, with no mark.
	return true;
}

bool TextureCache::DownloadImageMemory(ImageId id, Buffer* staging, bool capture, const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>& writer, const std::shared_ptr<std::atomic<bool>>& write_failed, bool trap) {
	// KYTY_FEX_FIXTURE_ALIAS_READ covers the buffer producer only: an image seed is not shown fresh nor covered by the backing, its
	// P callback drops a failed write, and the ring may wait for P under m_lock. Any image download refuses here, first.
	if (Common::GuestMemory::AliasReadFixture()) {
		LibKernel::Memory::AliasReadRefuseTerminal(LibKernel::Memory::AliasReadRefusal::SeedGpuDirty, "image_download", m_slot_images[id].info.data.address, m_slot_images[id].info.data.size);
	}
	const auto* cpu_access=LibKernel::Memory::ReadbackCpuAccess(writer.get());
	auto& image = m_slot_images[id];
	if (image.depth_id ? !capture || !CanDownloadStencil(image) : !CanDownload(image, capture)) {
		return false;
	}
	const auto range = image.info.data;
	if (!image.SafeToDownload()) {
		return false;
	}
	// The capture's staging buffer, or the download ring with a temporary buffer past its size.
	auto download = staging != nullptr
	                    ? StreamBuffer::Download {staging, staging->Mapped().data(), 0, nullptr}
	                    : m_buffer_cache.GetUtilityBuffer(MemoryUsage::Download)
	                          .MapDownload(range.size, std::max<uint64_t>(image.info.bytes_per_block, 4),
	                                       !TcLockOrder());
	bool backing_read = false;
	{
		backing_read = LibKernel::Memory::TryReadBacking(range.address, download.mapped, range.size);
	}
	if (!backing_read) {
		return false;
	}
	download.buffer->Flush(download.offset, range.size);

	if (image.depth_id) {
		DownloadStencil(image, *download.buffer, download.offset,cpu_access);
	} else {
		DownloadImage(image, *download.buffer, download.offset, range.size,
		              image.info.resources.levels,cpu_access);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureDownloadBytes, range.size);
	vk::BufferMemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eTransferWrite |
	                        vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = download.buffer->Handle();
	barrier.offset              = download.offset;
	barrier.size                = range.size;
	m_scheduler.EndRendering();
	m_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                                               vk::PipelineStageFlagBits::eHost, {}, 0, nullptr,
	                                               1, &barrier, 0, nullptr);
	// When shader writes are written back, guest accesses to its pages wait until the data lands.
	const bool trapped = trap || m_readback_storage_images;
	if (trapped) {
		{
			std::scoped_lock write_back_lock {m_write_back_mutex};
			m_write_backs.push_back({range, m_scheduler.CurrentTick()});
		}
		if (trap) {
			m_trapped_write_backs.fetch_add(1, std::memory_order_release);
		}
		m_page_manager.UpdatePageWatchers<true, true>(range.address, range.size);
	}
	m_scheduler.DeferPriorityOperation([this, download = std::move(download), range,
	                                    trapped, trap, writer = writer, write_failed]() mutable {
		download.buffer->Invalidate(download.offset, range.size);
		if (writer) {
			const std::span<const uint8_t> source(download.mapped,range.size);
			EXIT_IF(!LibKernel::Memory::PublishRetiredDirectGpuBacking(*writer,range.address,source));
		} else if (!LibKernel::Memory::TryWriteBacking(range.address, download.mapped, range.size)) {
			LOGF("TextureCache: skipped GPU download write without host backing "
			     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
			     range.address, range.size);
			if (write_failed) write_failed->store(true, std::memory_order_relaxed);
		}
		// The freed image was newer than any buffer copy of its memory: those upload it again.
		if (trap && range.Valid()) {
			m_buffer_cache.InvalidateWrittenBack(range.address, range.size);
		}
		if (trapped) {
			m_page_manager.UpdatePageWatchers<false, true>(range.address, range.size);
			// Priority operations run in queue order, so this write-back is the oldest.
			std::scoped_lock write_back_lock {m_write_back_mutex};
			m_write_backs.erase(m_write_backs.begin());
			if (trap) {
				m_trapped_write_backs.fetch_sub(1, std::memory_order_release);
			}
		}
		// Release the callback's pin before the scheduler wakes the publisher.
		writer.reset();
	}, range.address, range.End(), /*after_submission_fence=*/bool(writer));
	return true;
}

bool TextureCache::DownloadEvictedImage(ImageId id) {
	if (!DownloadImageMemory(id, nullptr, false, {}, {}, true)) {
		return false;
	}
	// Rare (memory pressure only): one console line at each power of two.
	static std::atomic<uint32_t> s_trapped {0};
	if (const auto n = s_trapped.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
		std::printf("Note: evicted image write-back held guest accesses until it landed (%u so far)\n", n);
	}
	return true;
}

uint64_t TextureCache::WriteBackTick(uint64_t address, uint64_t size) {
	const auto begin = Common::AlignDown(address, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(address + size, TRACKER_PAGE_SIZE);
	uint64_t   tick  = 0;

	std::scoped_lock write_back_lock {m_write_back_mutex};
	for (const auto& write_back: m_write_backs) {
		if (write_back.range.address < end && begin < write_back.range.End()) {
			tick = std::max(tick, write_back.tick);
		}
	}
	return tick;
}

void TextureCache::InvalidateMemoryFromGPU(uint64_t address, uint64_t size, uint8_t reason) {
	std::scoped_lock lock {m_lock};
	EraseEvictedClears({address, size});
	ForEachImageInRegion(address, size, [&](ImageId, Image& image) {
		if (image.info.data.address != address) {
			return;
		}
		if (RefreshProf::Enabled()) [[unlikely]] {
			RefreshProf::NoteDirty(image, reason, address, size);
		}
		image.ClearGpuModified();
		image.MarkBufferModified();
	});
}

// A partial write into a readable GPU-written image first publishes the image, so its other texels
// survive; any other image the write reaches re-uploads from the buffer cache at its next use.
void TextureCache::PrepareBufferWrite(uint64_t address, uint64_t size, uint8_t reason, bool cleared) {
	std::scoped_lock                lock {m_lock};
	EraseEvictedClears({address, size});
	Common::SmallVector<ImageId, 8> ids;
	ForEachImageInRegion(address, size, [&](ImageId id, Image&) { ids.push_back(id); });
	for (const auto id: ids) {
		auto&       image    = m_slot_images[id];
		const auto& data     = image.info.data;
		const bool  readable = !image.depth_id && CanDownload(image);
		if (cleared && data == GuestRange {address, size}) {
			// The image equals its memory: writing it back later would undo what the guest puts there next.
			if (readable && !image.info.HasStencil() && !m_readback_linear_images &&
			    !m_readback_tiled_images) {
				image.ClearGpuModified();
			}
			continue;
		}
		if (!readable && data.address != address) {
			continue;
		}
		const bool covered = address <= data.address && data.End() <= address + size;
		// An image that reaches past the fill keeps its pixels: the cleared image can be a stale one
		// inside a target still in use, which would show the fill once read back from the buffer.
		if (cleared && !covered) {
			continue;
		}
		if (readable && !covered && image.SafeToDownload() && BcAlias::Publish(*this, image)) {
			continue;
		}
		if (RefreshProf::Enabled()) [[unlikely]] {
			RefreshProf::NoteDirty(image, reason, address, size);
		}
		image.ClearGpuModified();
		image.MarkBufferModified();
	}
}

bool TextureCache::CopyToImage(uint64_t address, uint64_t source, uint64_t size) {
	std::scoped_lock lock {m_lock};
	Common::SmallVector<ImageId, 8> targets;
	ForEachImageInRegion(address, size, [&](ImageId id, Image&) { targets.push_back(id); });
	if (targets.size() != 1) {
		return false;
	}
	auto&       image           = m_slot_images[targets.front()];
	const auto& info            = image.info;
	bool        source_modified = false;
	ForEachImageInRegion(source, size, [&](ImageId, Image& owner) {
		source_modified = owner.IsGpuModified();
		return source_modified;
	});
	if (image.depth_id || !image.SafeToDownload() || !CanDownload(image) || !info.IsTiled() ||
	    info.IsVolume() || info.IsDepth() || info.HasMetadata() || address < info.data.address ||
	    source_modified) {
		return false;
	}
	// Each layer holds its levels from the smallest up, and the tail levels share one block.
	const auto layers  = info.resources.layers;
	const auto stride  = info.data.size / layers;
	const auto offset  = address - info.data.address;
	const auto begin   = offset % stride;
	const auto end     = begin + size;
	uint64_t   covered = begin;
	uint32_t   first   = 0;
	uint32_t   count   = 0;
	for (uint32_t level = info.resources.levels; level-- > 0;) {
		const auto& mip     = info.mip_layout[level];
		const auto  mip_end = mip.offset + mip.size / layers;
		if (mip_end <= begin || mip.offset >= end) {
			continue;
		}
		if (mip.offset < begin) {
			return false;
		}
		covered = mip_end;
		first   = level;
		count++;
	}
	if (covered != end) {
		return false;
	}
	ImageInfo  part   = info;
	const auto extent = info.MipExtent(first);
	part.data.size    = size;
	part.extent       = {extent.width, extent.height, 1};
	part.resources    = {count, 1};
	part.pitch        = std::max(info.pitch >> first, 1u);
	part.first_tail_level -= std::min(first, info.first_tail_level);
	for (uint32_t level = 0; level < count; level++) {
		auto& mip = part.mip_layout[level] = info.mip_layout[first + level];
		mip.offset -= begin;
		mip.size /= layers;
	}
	const auto [buffer, source_offset] = m_buffer_cache.ObtainBuffer(source, size, false);
	// The layer index enters the swizzle of render-target and depth tiles.
	const auto layer  = static_cast<uint32_t>(offset / stride);
	const auto texels = m_tiler.Detile(buffer->Handle(), source_offset, part, layer);
	auto       copies = part.BufferCopies(texels.offset);
	for (auto& copy: copies) {
		copy.imageSubresource.mipLevel += first;
		copy.imageSubresource.baseArrayLayer = layer;
	}
	image.Upload(copies, texels.buffer, texels.offset, texels.size);
	// A GPU DMA write into the image, recorded now; it sets no mark (the image keeps its own).
	// The per-level hashes of the last refresh no longer describe the image (DeferRefresh).
	image.refresh_note.native_is_guest = false;
	return true;
}

// KYTY_TEXTURE_INVALIDATE_SKIP: 1 (default) an invalidation of memory without images returns before
// the cache lock, which guest threads otherwise wait for; 0 always takes it.
static bool InvalidateSkipEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_TEXTURE_INVALIDATE_SKIP");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled && !PerfStats::AbOff("texture_invalidate_skip");
}

void TextureCache::InvalidateMemory(uint64_t address, uint64_t size, uint8_t reason) {
	const auto page_begin = Common::AlignDown(address, TRACKER_PAGE_SIZE);
	const auto page_end   = Common::AlignUp(address + size, TRACKER_PAGE_SIZE);
	if (InvalidateSkipEnabled() && !m_image_presence.MayHold(page_begin, page_end - page_begin)) {
		return;
	}
	std::scoped_lock lock {m_lock};
	InvalidateMemoryLocked(address, size, reason);
}

void TextureCache::InvalidateMemoryLocked(uint64_t address, uint64_t size, uint8_t reason) {
	EraseEvictedClears({address, size});
	const auto       page_begin = Common::AlignDown(address, TRACKER_PAGE_SIZE);
	const auto       page_end   = Common::AlignUp(address + size, TRACKER_PAGE_SIZE);
	Common::SmallVector<ImageId, 8> image_ids;
	ForEachImageInRegion(page_begin, page_end - page_begin,
	                     [&](ImageId id, Image&) { image_ids.push_back(id); });
	for (const auto id: image_ids) {
		auto& owner = m_slot_images[id];
		if (MemTrackProf::Enabled()) {
			MemTrackProf::NoteTextureHit();
		}
		if (owner.Overlaps(address, size)) {
			if (RefreshProf::Enabled()) [[unlikely]] {
				RefreshProf::NoteDirty(owner, reason, address, size);
			}
			// KYTY_REFRESH_SKIP_SAME: a fault keeps the watch below its page, so a later refresh knows
			// that only bytes from there on may have changed (DeferRefresh).
			if (reason == RefreshProf::CpuFault && RefreshProf::SkipSameMode() != 0 && owner.IsTracked() &&
			    owner.track_addr == owner.info.data.address) [[unlikely]] {
				const auto page = Common::AlignDown(address, TRACKER_PAGE_SIZE);
				owner.MarkCpuFaultDirty();
				owner.refresh_note.fault_from = std::min(owner.refresh_note.fault_from, page);
				UntrackImageFrom(id, page);
				continue;
			}
			owner.MarkCpuDirty();
			UntrackImage(id);
			continue;
		}
		const auto image_begin = owner.info.data.address;
		const auto image_end   = owner.info.data.End();
		if (page_end < image_end) {
			UntrackImageHead(id);
		} else if (image_begin < page_begin) {
			UntrackImageTail(id);
		} else {
			MarkAsMaybeDirty(id, owner);
		}
	}
}

bool TextureCache::IsMeta(uint64_t address) {
	std::scoped_lock lock {m_lock};
	const auto       found = m_surface_metas.find(address);
	return found != m_surface_metas.end();
}

bool TextureCache::IsMetaCleared(uint64_t address, uint32_t slice) {
	std::scoped_lock lock {m_lock};
	const auto       found = m_surface_metas.find(address);
	if (found == m_surface_metas.end() || slice >= found->second.clear_mask.size()) {
		return false;
	}
	return found->second.clear_mask.test(slice);
}

bool TextureCache::ClearMeta(uint64_t address) {
	std::scoped_lock lock {m_lock};
	const auto       found = m_surface_metas.find(address);
	if (found == m_surface_metas.end()) {
		return false;
	}
	found->second.clear_mask.set();
	return true;
}

// Under one lock: an unmap on another thread cannot drop a surface between the check and the clear.
bool TextureCache::ClearMetaSurfaces(std::span<const MetaClearTarget> targets) {
	std::scoped_lock lock {m_lock};
	bool             any_written = false;
	for (const auto& target: targets) {
		// A written binding must be metadata; a read-only one must not be (input to the dispatch).
		if (target.written != m_surface_metas.contains(target.address)) {
			return false;
		}
		any_written |= target.written;
	}
	if (!any_written) {
		return false;
	}
	bool whole_layers = true;
	for (const auto& target: targets) {
		if (target.written) {
			auto& metadata = m_surface_metas.find(target.address)->second;
			metadata.clear_mask.set();
			whole_layers &= IsHtileLayerWrite(target.address, metadata.depth_address, target.size);
		}
	}
	NoteComputeMetaClear(whole_layers, targets);
	return whole_layers;
}

// The depth image that last bound this HTile range still owns it, and [address, address + size)
// is a whole number of its HTile layers, at most all of them.
bool TextureCache::IsHtileLayerWrite(uint64_t address, uint64_t depth_address, uint64_t size) {
	bool whole = false;
	ForEachImageInRegion(depth_address, 1, [&](ImageId, Image& image) {
		TileSizeAlign layer {};
		if (whole || !image.registered || image.depth_id || image.info.data.address != depth_address ||
		    image.info.metadata.kind != ImageMetadataKind::Htile ||
		    image.info.metadata.range.address != address ||
		    !TileGetHtileSize(image.info.extent.width, image.info.extent.height, layer) || layer.size == 0) {
			return;
		}
		whole = size != 0 && size % layer.size == 0 && size / layer.size <= image.info.resources.layers;
	});
	return whole;
}

// Accepted (dropped) and refused (run, clear still marked) compute HTile clears: one console line
// at each power of two, the refusals with the sizes that decided them.
void TextureCache::NoteComputeMetaClear(bool accepted, std::span<const MetaClearTarget> targets) {
	static std::atomic<uint32_t> s_accepted {0};
	static std::atomic<uint32_t> s_refused {0};
	const auto n = (accepted ? s_accepted : s_refused).fetch_add(1, std::memory_order_relaxed) + 1;
	if (!std::has_single_bit(n)) {
		return;
	}
	const auto first = std::ranges::find_if(targets, [](const auto& target) { return target.written; });
	std::printf("Note: compute HTile clear %s (%u so far): 0x%016" PRIx64 " size 0x%" PRIx64 "\n",
	            accepted ? "dropped as a clear" : "runs, not whole HTile layers", n, first->address,
	            first->size);
}

bool TextureCache::TouchMeta(uint64_t address, uint32_t slice, bool is_clear) {
	std::scoped_lock lock {m_lock};
	const auto       found = m_surface_metas.find(address);
	if (found == m_surface_metas.end() || slice >= found->second.clear_mask.size()) {
		return false;
	}
	found->second.clear_mask.set(slice, is_clear);
	return true;
}

bool TextureCache::ConsumeMetaClears(CommandBuffer& command, ImageId id, uint32_t base_layer,
                                     uint32_t layer_count, vk::ImageAspectFlags aspects,
                                     const vk::ClearDepthStencilValue& clear, bool load_clear) {
	std::scoped_lock lock {m_lock};
	const auto&      image = m_slot_images[id];
	const auto       found = m_surface_metas.find(image.info.metadata.range.address);
	if (image.info.metadata.kind != ImageMetadataKind::Htile || found == m_surface_metas.end()) {
		return false;
	}
	auto& pending = found->second.clear_mask;
	if (layer_count == 0 || base_layer >= pending.size() || layer_count > pending.size() - base_layer) {
		return false;
	}
	bool all_pending = load_clear;
	for (uint32_t layer = base_layer; layer < base_layer + layer_count; layer++) {
		all_pending &= pending.test(layer);
	}
	vk::ClearValue value {};
	value.depthStencil       = clear;
	value.depthStencil.depth = HostDepthClear(image.backing.format, clear.depth);
	for (uint32_t layer = base_layer; layer < base_layer + layer_count; layer++) {
		if (!all_pending && aspects && pending.test(layer)) {
			ClearImage(command, id, image.backing.format, {aspects, 0, 1, layer, 1}, value);
		}
		pending.reset(layer);
	}
	return all_pending;
}

bool TextureCache::IsRegionRegistered(uint64_t address, uint64_t size) {
	std::scoped_lock lock {m_lock};
	bool             registered = false;
	ForEachImageInRegion(address, size, [&](ImageId, Image&) {
		registered = true;
		return true;
	});
	return registered;
}

bool TextureCache::UnmapMemory(uint64_t address, uint64_t size, bool retired, bool save) {
	std::scoped_lock lock {m_lock};
	m_surface_metas.erase(m_surface_metas.lower_bound(address),
	                      m_surface_metas.lower_bound(address + size));
	EraseEvictedClears({address, size});
	for (auto it = m_evicted_clears.begin(); it != m_evicted_clears.end();) {
		const auto& kept = (it++)->second;
		if (kept.depth.address < address + size && address < kept.depth.End()) {
			EraseEvictedClears(GuestRange {kept.htile});
		}
	}
	std::vector<ImageId> deleted_images;
	ForEachImageInRegion(address, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
	// Overlapping images are written back oldest first, so the newest bytes land last.
	std::ranges::stable_sort(deleted_images, {},
	                         [&](ImageId id) { return m_slot_images[id].gpu_write_seq; });
	bool write_back = false;
	for (const auto id: deleted_images) {
		auto owner = m_slot_images.try_get(id);
		if (owner == nullptr) {
			continue;
		}
		if (save && m_scheduler.Active() && owner->registered && owner->IsGpuModified()) {
			ResolveEdgeWrites(id, *owner);
			write_back |= DownloadImageMemory(id, nullptr, false, {}, {}, true);
		}
		FreeImage(id, retired);
	}
	return write_back;
}

void TextureCache::RunGarbageCollector() {
	std::scoped_lock lock {m_lock};
	const uint64_t   tick = m_gc_tick++;
	m_frame_start_write_seq.store(Image::gpu_writes.load(std::memory_order_relaxed), std::memory_order_relaxed);
	if (m_graphics.CanReportMemoryUsage()) {
		m_total_used_memory = m_graphics.GetDeviceMemoryUsage();
	}
	if (m_total_used_memory < m_trigger_gc_memory) {
		return;
	}
	const auto collect = [&](bool allow_aggressive) {
		bool     pressured  = m_total_used_memory >= m_pressure_gc_memory;
		bool     aggressive = allow_aggressive && m_total_used_memory >= m_critical_gc_memory;
		uint64_t age        = 16;
		size_t   deletions  = 10;
		if (aggressive) {
			age       = 160;
			deletions = 40;
		} else if (pressured) {
			age       = 80;
			deletions = 20;
		}
		age = std::min(age, tick);
		std::vector<ImageId> candidates;
		// Deleting depth recursively deletes its stencil association, so finish LRU traversal
		// first.
		m_lru_cache.ForEachItemBelow(tick - age, [&](ImageId id) { candidates.push_back(id); });
		for (const auto id: candidates) {
			if (deletions == 0) {
				break;
			}
			auto owner = m_slot_images.try_get(id);
			if (owner == nullptr || !owner->registered || owner->depth_id) {
				continue;
			}
			if (owner->heap_refs.load(std::memory_order_relaxed) != 0u) {
				// Resident heaps sample it without touching it.
				TouchImage(*owner);
				continue;
			}
			// An edge write means the guest reused the memory: free the image without download.
			if (pressured) {
				ResolveEdgeWrites(id, *owner);
			} else {
				MarkDirtyIfEdgesModified(*owner);
			}
			// A write beside a small image: tracking it to settle the doubt would cost a guest fault per
			// frame, so it only stays, as any GPU-written image does without memory pressure.
			if (!pressured && owner->IsGpuModified() && !owner->IsBufferModified() &&
			    owner->OnlyWrittenBeside()) {
				continue;
			}
			if (owner->SafeToDownload() &&
			    (!pressured || owner->info.HasStencil() || !DownloadEvictedImage(id))) {
				continue;
			}
			--deletions;
			EvictImage(id);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureEvictions);
			if (m_total_used_memory < m_critical_gc_memory && aggressive) {
				deletions >>= 2;
				aggressive = false;
			}
			if (m_total_used_memory < m_pressure_gc_memory && pressured) {
				deletions >>= 1;
				pressured = false;
			}
		}
	};
	collect(false);
	if (m_total_used_memory >= m_critical_gc_memory) {
		collect(true);
	}
}

void TextureCache::DownloadGpuModified(std::vector<GpuCapture::Unpublished>* skipped,
                                       std::vector<GpuCapture::Published>*   written) {
	std::vector<ImageId> ids;
	const auto           limit = m_buffer_cache.GetUtilityBuffer(MemoryUsage::Download).Size();
	{
		std::scoped_lock lock {m_lock};
		m_slot_images.ForEach([&](ImageId id, Image& image) {
			if (!image.registered || !image.IsGpuModified()) return;
			const auto* owner  = image.depth_id ? &m_slot_images[image.depth_id] : nullptr;
			const char* reason = owner != nullptr && owner->info.samples != 1 ? "stencil_msaa"
			                     : owner != nullptr && owner->info.metadata.stencil_compressed ? "stencil_compressed"
			                     : !image.SafeToDownload()    ? "cpu_or_buffer_modified"
			                     : owner != nullptr           ? (CanDownloadStencil(image) ? nullptr : "stencil_format")
			                     : CanDownload(image, true)   ? nullptr
			                     : image.info.samples != 1    ? "msaa"
			                     : UploadBinding(image) == BindingType::DepthTarget ? "depth_format"
			                                                                        : "format";
			if (reason == nullptr) {
				ids.push_back(id);
			} else if (skipped != nullptr) {
				skipped->push_back({image.info.data.address, image.info.data.size, reason});
			}
		});
		// Oldest GPU write first: where a stale registered image overlaps a newer one, the newer bytes land last.
		std::ranges::stable_sort(ids, {}, [&](ImageId id) { return m_slot_images[id].gpu_write_seq; });
	}
	// One image at a time: the download buffer is reused; a larger image gets its own buffer.
	for (const auto id: ids) {
		bool                    downloaded = false;
		std::unique_ptr<Buffer> staging;
		{
			std::scoped_lock lock {m_lock};
			const auto       size = m_slot_images[id].info.data.size;
			if (size > limit) {
				staging = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
				                                   vk::BufferUsageFlagBits::eTransferDst, size);
			}
			downloaded       = DownloadImageMemory(id, staging.get(), true);
			const auto& image = m_slot_images[id];
			if (!downloaded && skipped != nullptr) {
				skipped->push_back({image.info.data.address, image.info.data.size, "backing"});
			}
			if (downloaded && written != nullptr) {
				written->push_back({image.info.data.address, image.info.data.size, image.gpu_write_seq, id.index,
				                    image.depth_id            ? "stencil"
				                    : image.info.IsDepth()    ? "depth"
				                    : image.usage.render_target ? "color"
				                                                : "other"});
			}
		}
		if (downloaded) {
			m_scheduler.Finish();
			m_scheduler.WaitPriorityOperations(m_scheduler.CurrentTick() - 1);
		}
	}
}

bool TextureCache::Thumbnail(uint64_t address, uint64_t size, uint32_t width, uint32_t height,
                             std::vector<uint8_t>& rgba) {
	VulkanImage             converted;
	std::unique_ptr<Buffer> download;
	vk::Extent3D            extent;
	{
		std::scoped_lock lock {m_lock};
		Image*           source = nullptr;
		for (const auto id: FindImagesInRegion(address, size)) {
			auto& image = m_slot_images[id];
			if (image.info.data.address != address || image.info.data.size > size || !image.registered ||
			    !image.IsGpuModified() || !image.usage.render_target || image.info.IsDepth() || image.depth_id ||
			    image.info.samples != 1 || image.backing.image == nullptr) {
				continue;
			}
			if (source == nullptr || image.gpu_write_seq > source->gpu_write_seq) source = &image;
		}
		if (source == nullptr || !(m_graphics.GetFormatProperties(source->backing.format).optimalTilingFeatures &
		                           vk::FormatFeatureFlagBits::eBlitSrc)) {
			return false;
		}
		extent = vk::Extent3D {source->backing.extent.width, source->backing.extent.height, 1};
		vk::ImageCreateInfo create {};
		create.imageType   = vk::ImageType::e2D;
		create.extent      = extent;
		create.mipLevels   = 1;
		create.arrayLayers = 1;
		create.format      = vk::Format::eR8G8B8A8Unorm;
		create.tiling      = vk::ImageTiling::eOptimal;
		create.usage       = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
		create.samples     = vk::SampleCountFlagBits::e1;
		if (!m_graphics.CreateImage(create, converted)) return false;
		download = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                    vk::BufferUsageFlagBits::eTransferDst, uint64_t {extent.width} * extent.height * 4);
		m_scheduler.EndRendering();
		auto command = m_scheduler.Current().Handle();
		source->Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, std::nullopt, command);
		const vk::ImageSubresourceRange color {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		vk::ImageMemoryBarrier          barrier {};
		barrier.dstAccessMask       = vk::AccessFlagBits::eTransferWrite;
		barrier.oldLayout           = vk::ImageLayout::eUndefined;
		barrier.newLayout           = vk::ImageLayout::eTransferDstOptimal;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image               = converted.image;
		barrier.subresourceRange    = color;
		command.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {}, 0,
		                        nullptr, 0, nullptr, 1, &barrier);
		const vk::Offset3D corner {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1};
		vk::ImageBlit      blit {};
		blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.dstSubresource = blit.srcSubresource;
		blit.srcOffsets[1]  = corner;
		blit.dstOffsets[1]  = corner;
		// Same size: the blit only converts the format (sRGB decoded, floats clamped to [0, 1]).
		command.blitImage(source->backing.image, vk::ImageLayout::eTransferSrcOptimal, converted.image,
		                  vk::ImageLayout::eTransferDstOptimal, 1, &blit, vk::Filter::eNearest);
		barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
		barrier.oldLayout     = vk::ImageLayout::eTransferDstOptimal;
		barrier.newLayout     = vk::ImageLayout::eTransferSrcOptimal;
		command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, 0,
		                        nullptr, 0, nullptr, 1, &barrier);
		vk::BufferImageCopy copy {};
		copy.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		copy.imageExtent      = extent;
		command.copyImageToBuffer(converted.image, vk::ImageLayout::eTransferSrcOptimal, download->Handle(), 1, &copy);
		vk::BufferMemoryBarrier host {};
		host.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
		host.dstAccessMask       = vk::AccessFlagBits::eHostRead;
		host.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		host.buffer              = download->Handle();
		host.size                = download->Size();
		command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 0, nullptr,
		                        1, &host, 0, nullptr);
	}
	m_scheduler.Finish();
	download->Invalidate(0, download->Size());
	m_graphics.DeleteImage(converted);
	// Box filter: each thumbnail pixel is the rounded mean of the source pixels its cell covers.
	const auto* pixels = download->Mapped().data();
	rgba.assign(size_t {width} * height * 4, 0);
	for (uint32_t ty = 0; ty < height; ty++) {
		for (uint32_t tx = 0; tx < width; tx++) {
			const uint64_t x0 = uint64_t {tx} * extent.width / width, x1 = std::max(x0 + 1, uint64_t {tx + 1} * extent.width / width);
			const uint64_t y0 = uint64_t {ty} * extent.height / height, y1 = std::max(y0 + 1, uint64_t {ty + 1} * extent.height / height);
			uint64_t       sum[4] {};
			for (uint64_t y = y0; y < y1; y++) {
				for (uint64_t x = x0; x < x1; x++) {
					for (int c = 0; c < 4; c++) sum[c] += pixels[(y * extent.width + x) * 4 + c];
				}
			}
			const uint64_t count = (x1 - x0) * (y1 - y0); // >= 1: x0 < x1 <= width, y0 < y1 <= height
			for (int c = 0; c < 4; c++) {
				rgba[(size_t {ty} * width + tx) * 4 + c] = static_cast<uint8_t>((sum[c] + count / 2) / count);
			}
		}
	}
	return true;
}

void TextureCache::ProcessDownloadImages() {
	if (!m_readback_linear_images && !m_readback_tiled_images) {
		return;
	}
	(void)DownloadQueuedImages();
}

bool TextureCache::WriteBackImages() {
	return DownloadQueuedImages(!m_readback_storage_images);
}

bool TextureCache::DownloadQueuedImages(bool written_back_only) {
	std::scoped_lock lock {m_lock};
	bool             downloaded = false;
	// Images queued for the suspend point only (tiled readback) stay queued.
	std::erase_if(m_download_images, [&](ImageId id) {
		auto& image = m_slot_images[id];
		if (written_back_only && !WritesBackStorage(image.info)) {
			return false;
		}
		if (image.IsGpuModified()) {
			downloaded |= DownloadImageMemory(id, nullptr, false, {}, {}, written_back_only);
		}
		return true;
	});
	return downloaded;
}

} // namespace Libs::Graphics
