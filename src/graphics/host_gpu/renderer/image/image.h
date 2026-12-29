#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_IMAGE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_IMAGE_H_

#include "common/alignment.h"
#include "common/assert.h"
#include "common/guestMemory.h"
#include "common/slotVector.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"

#include <array>
#include <atomic>
#include <compare>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace Libs::Graphics {

class Buffer;
class CommandScheduler;
class TileManager;
struct ImageTestAccess;

using ImageId = Common::SlotId;

// Device init: whether stencil image -> image copies into depth/stencil attachments must go
// through a buffer. KYTY_STENCIL_COPY_VIA_BUFFER=0/1 forces it; otherwise (auto) a probe runs the
// copies the AMD proprietary driver drops. Logs the result.
[[nodiscard]] bool ResolveStencilCopyViaBuffer(GraphicContext& graphics);

struct CachedImageView {
	ImageViewInfo info;
	vk::ImageView view = nullptr;
};

struct ImageUsage {
	bool render_target = false;
	bool video_out     = false;
	bool storage       = false;
};

// KYTY_SKIP_REPEATED_IMAGE_BARRIERS=0 disables (in-session A/B flag repeated_image_barriers): image
// barriers that only repeat a write hazard already ordered are not recorded (Image::Transit inside
// a dispatch chain, and the same General transition twice in one binding commit).
[[nodiscard]] bool SkipRepeatedImageBarriers() noexcept;

// KYTY_STORAGE_IMAGES_STAY_GENERAL=0 disables (in-session A/B flag storage_images_stay_general): a
// sampled binding of an image that a storage binding left in General samples it in General instead
// of moving it to the read layout and back, and inside a dispatch chain a General -> General barrier
// that only changes the access is left to the chain like a repeated one (needs
// SkipRepeatedImageBarriers).
[[nodiscard]] bool StorageImagesStayGeneral() noexcept;

class Image;

// KYTY_SKIP_REPEATED_IMAGE_BARRIERS_VERIFY=1 (default 0; its "PERF imgskip" line needs
// KYTY_PERF_STATS): every barrier SkipRepeatedImageBarriers leaves out is counted by reason. A
// skip left to the dispatch chain is checked at the dispatch it was recorded for
// (DispatchChain::CheckSkippedImage); a repeated General transition of one binding commit is
// checked against the image's tracked state.
namespace ImageSkipVerify {
[[nodiscard]] bool Enabled() noexcept;
struct ChainSkip {
	const Image* image      = nullptr;
	uint64_t     generation = 0;
	uint64_t     buffer     = 0;
	bool         covered    = false;
	bool         older      = false;
};
// This thread's chain skips since the last dispatch check.
[[nodiscard]] std::vector<ChainSkip>& PendingChainSkips() noexcept;
void NoteCommitSkip(bool state_matches) noexcept;
// fault: a DispatchChain::SkipFault.
void NoteChainCheck(uint8_t fault, const Image& image, uint64_t shader_hash) noexcept;
void Report(double seconds, uint64_t frames);
} // namespace ImageSkipVerify

struct ImageBinding {
	vk::ImageLayout  attachment_layout = vk::ImageLayout::eUndefined;
	vk::AccessFlags2 attachment_access;
	bool             is_bound      = false;
	bool             is_target     = false;
	bool             needs_rebind  = false;
	bool             force_general = false;
	bool             shader_write  = false;
};

class Image final {
public:
	Image(GraphicContext& graphics, CommandScheduler& scheduler, const ImageInfo& info);
	~Image();
	KYTY_CLASS_NO_COPY(Image);

	// Destroys the views and the host image; safe to call again (the destructor does).
	void ReleaseBacking();

	[[nodiscard]] vk::ImageView FindView(const ImageViewInfo& view_info);
	using Barriers = std::vector<vk::ImageMemoryBarrier2>;
	[[nodiscard]] Barriers GetBarriers(vk::ImageLayout                      destination_layout,
	                                   vk::AccessFlags2                     destination_access,
	                                   vk::PipelineStageFlags2              destination_stage,
	                                   std::optional<ImageSubresourceRange> range);
	void Transit(vk::ImageLayout destination_layout, vk::AccessFlags2 destination_access,
	             std::optional<ImageSubresourceRange> range, vk::CommandBuffer command_buffer);
	// A color storage image outside the resident heaps with every subresource in General: a sampled
	// binding can read it there (StorageImagesStayGeneral). Decided on the whole image, so every
	// sampled binding of the image in one binding commit picks the same layout.
	[[nodiscard]] bool SampleInGeneral() const;
	void Upload(std::span<const vk::BufferImageCopy> copies, vk::Buffer buffer, uint64_t offset,
	            uint64_t size);
	void Download(std::span<const vk::BufferImageCopy> copies, vk::Buffer buffer, uint64_t offset,
	              uint64_t size);
	// Copies the color or depth aspect, or with stencil=true only the stencil aspect.
	void CopyImage(Image& source, bool stencil = false);
	void Resolve(Image& source, const ImageSubresourceRange& source_range,
	             const ImageSubresourceRange& destination_range);
	void CopyImageWithBuffer(Image& source, Buffer& buffer, TileManager& tiler);
	void CopyMip(Image& source, uint32_t mip, uint32_t layer, Buffer& scratch);
	// vkCmdCopyImage of `regions` with source in eTransferSrcOptimal and this image in
	// eTransferDstOptimal. With GraphicContext::stencil_copy_via_buffer, stencil regions the driver
	// would drop go image -> scratch -> image instead.
	void CopyRegions(Image& source, std::span<const vk::ImageCopy> regions, Buffer& scratch,
	                 vk::CommandBuffer command);

	void MarkCpuDirty() {
		m_cpu_dirty       = true;
		m_maybe_cpu_dirty = false;
		refresh_note.fault_only = false;
		HeapChanged();
	}
	// A guest CPU write fault on the tracked range (KYTY_REFRESH_SKIP_SAME): the caller stops watching
	// the range from the fault page on, so every byte that may have changed lies past track_addr_end.
	void MarkCpuFaultDirty() {
		if (!IsCpuDirty() && !m_buffer_modified) {
			refresh_note.fault_only = true;
		}
		m_cpu_dirty       = true;
		m_maybe_cpu_dirty = false;
		HeapChanged();
	}

	[[nodiscard]] bool IsCpuDirty() const { return m_cpu_dirty || m_maybe_cpu_dirty; }
	[[nodiscard]] bool IsDefinitelyCpuDirty() const { return m_cpu_dirty; }
	[[nodiscard]] bool IsMaybeCpuDirty() const { return m_maybe_cpu_dirty; }
	void               MarkMaybeCpuDirty() {
		if (!IsCpuDirty()) {
			m_maybe_cpu_hash  = HashGuestEdges();
			m_maybe_cpu_dirty = true;
			refresh_note.fault_only = false;
			HeapChanged();
		}
	}
	// A CPU write beside a maybe-dirty image left its own bytes alone.
	[[nodiscard]] bool OnlyWrittenBeside() const {
		return m_maybe_cpu_dirty && HashGuestEdges() == m_maybe_cpu_hash;
	}
	void ResolveMaybeCpuHash(uint64_t hash) {
		m_maybe_cpu_dirty = false;
		m_cpu_dirty       = hash != m_maybe_cpu_hash;
	}

	void RefreshComplete() {
		m_cpu_dirty       = false;
		m_maybe_cpu_dirty = false;
		refresh_note.fault_only = false;
		refresh_note.deferred   = false;
		refresh_note.fault_from = UINT64_MAX;
	}

	[[nodiscard]] bool IsGpuModified() const noexcept { return m_gpu_modified; }
	// `stamp` (GpuCapture::StampWrites() or KYTY_TEXCACHE_OVERLAP_INVALIDATE): also record the order of
	// this write among all images; off, the shared counter is never touched (the front and back CP
	// threads would bounce its cache line).
	void               MarkGpuModified(bool stamp) noexcept {
		m_gpu_modified = true;
		refresh_note.hash_valid      = false;
		refresh_note.native_is_guest = false;
		if (stamp) [[unlikely]] {
			// Load and store, not a locked add: callers hold the texture cache lock, and a duplicate value
			// would only tie two images in the publish order.
			gpu_write_seq = gpu_writes.load(std::memory_order_relaxed) + 1u;
			gpu_writes.store(gpu_write_seq, std::memory_order_relaxed);
		}
	}
	// KYTY_TEXCACHE_OVERLAP_INVALIDATE: after a MarkGpuModified, levels [base, base + count) take its order
	// when the write covered all their layers; levels still holding guest bytes go back to 0 (oldest).
	void StampLevels(bool was_gpu_modified, uint32_t base, uint32_t count, bool all_layers) noexcept {
		for (uint32_t level = 0; level < level_write_seq.size(); ++level) {
			if (level >= base && level - base < count && all_layers) {
				level_write_seq[level] = gpu_write_seq;
			} else if (!was_gpu_modified) {
				level_write_seq[level] = 0;
			}
		}
	}
	void               ClearGpuModified() noexcept { m_gpu_modified = false; stencil_writes = 0; }

	[[nodiscard]] bool IsBufferModified() const noexcept { return m_buffer_modified; }
	void               MarkBufferModified() {
		m_buffer_modified = true;
		refresh_note.fault_only = false;
		HeapChanged();
	}
	void               ClearBufferModified() noexcept { m_buffer_modified = false; }

	[[nodiscard]] bool Overlaps(uint64_t address, uint64_t size) const noexcept {
		return info.data.address < address + size && address < info.data.End();
	}
	[[nodiscard]] bool SafeToDownload() const noexcept {
		return IsGpuModified() && !IsBufferModified() && !IsCpuDirty();
	}
	[[nodiscard]] bool IsTracked() const noexcept { return track_addr != 0 && track_addr_end != 0; }
	[[nodiscard]] uint64_t AccountedSize() const noexcept {
		return backing.image == nullptr ? 0 : Common::AlignUp(info.data.size, 1024);
	}
	[[nodiscard]] uint64_t HashGuestEdges() const;
	[[nodiscard]] vk::ImageLayout ReadLayout() const noexcept {
		return info.IsDepth() ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
		                      : vk::ImageLayout::eShaderReadOnlyOptimal;
	}
	struct HeapChange {
		GuestRange data;
		uint64_t   serial = 0;
	};

	// Resident image heaps sample an image without rediscovering it until it changes its
	// contents, tracking, identity or layout, which queues a heap change.
	void HeapChanged() const {
		if (heap_refs.load(std::memory_order_relaxed) != 0u) {
			std::scoped_lock lock {heap_mutex};
			heap_changes.push_back({info.data, serial});
		}
	}

	static inline std::mutex              heap_mutex; // After TextureCache::m_lock.
	static inline std::vector<HeapChange> heap_changes;
	static inline std::atomic<uint64_t>   serials {0};
	static inline std::atomic<uint64_t>   gpu_writes {0};

	// Unique per image, unlike ImageId: freed slots are reused.
	const uint64_t   serial = serials.fetch_add(1u, std::memory_order_relaxed) + 1u;
	ImageInfo        info;
	VulkanImage      backing;
	std::vector<CachedImageView> views;
	ImageUsage       usage;
	ImageBinding     binding;
	bool             registered     = false;
	uint64_t         track_addr     = 0;
	uint64_t         track_addr_end = 0;
	// XXH3 of the image's bytes on its untracked head and tail pages; 0 while tracked.
	uint64_t         head_hash      = 0;
	uint64_t         tail_hash      = 0;
	ImageId          depth_id {};
	// Single-sample copy of sample 0, for shaders that read this multisampled image as 2D.
	ImageId          first_sample_id {};
	// Another description of the same guest bytes stays registered beside this one while both
	// only mirror those bytes (KYTY_IMAGE_CHURN_OPT); a GPU write to either drops the others.
	bool             guest_siblings = false;
	// KYTY_REFRESH_PROF: RefreshProf::StencilWrite marks of the draws that marked this stencil plane GPU-modified.
	uint8_t          stencil_writes = 0;
	// Stencil associations that refer to this depth image.
	std::vector<ImageId> stencil_ids;
	// The current stencil plane's mapping into the depth image, also retained by its association.
	ImageSubresourceRange stencil_subresources;
	uint64_t         tick_accessed_last = 0;
	// Order of the last MarkGpuModified among all images: overlapping images are written back oldest first.
	uint64_t         gpu_write_seq      = 0;
	// A depth target: its gpu_write_seq when a draw last cleared its depth.
	uint64_t         depth_clear_seq    = 0;
	// Per level: order of the last GPU write that covered every layer of it (0: none, or guest bytes).
	// shortcut: a write over part of a level (scissor, partial dispatch) counts as all of it; track
	// rectangles if a stale block shows again.
	std::array<uint64_t, 16> level_write_seq {};
	// TextureCache::MaterializeColorClear's last check that found none of `keys` left in these
	// metadata runs. It holds while BufferCache::ColorMetadataEpoch() keeps the recorded value.
	struct ColorClearCheck {
		uint64_t address = 0;
		uint64_t stride  = 0;
		uint32_t size    = 0;
		uint32_t count   = 0;
		uint32_t keys    = 0;
		uint64_t epoch   = UINT64_MAX;
		bool     operator==(const ColorClearCheck&) const = default;
	} color_clear_check;
	size_t           lru_id             = 0;
	// The tick of this image's last LRU touch (LeastRecentlyUsedCache::TouchOnce).
	uint64_t         lru_touch_tick     = std::numeric_limits<uint64_t>::max();
	// KYTY_REFRESH_PROF / KYTY_REFRESH_SKIP_SAME (cache/refreshProf.h): dirty marks since the last
	// upload (span image-relative), and the guest bytes' hash at the last guest-sourced upload while
	// the native image still holds exactly those bytes.
	struct RefreshNote {
		uint64_t lo         = UINT64_MAX;
		uint64_t hi         = 0;
		uint64_t hash       = 0;
		uint32_t marks      = 0;
		uint32_t reasons    = 0;
		uint32_t uploads    = 0;
		uint8_t  reason     = 0;
		bool     hash_valid = false;
		// The native image holds the guest bytes of its last upload from guest memory (no GPU write since).
		bool native_is_guest = false;
		// Every dirty mark since that upload was a CPU write fault handled by MarkCpuFaultDirty.
		bool fault_only = false;
		// A refresh was already deferred in this dirty cycle (profiler counts it once).
		bool deferred = false;
		// Lowest fault page since that upload: a TrackImage in between must not hide earlier writes.
		uint64_t fault_from = UINT64_MAX;
		// KYTY_REFRESH_SKIP_SAME=2: per-level guest hashes at the last guest-sourced upload.
		std::array<uint64_t, 16> level_hash {};
	} refresh_note;
	// Resident image heap elements that select this image.
	std::atomic<uint32_t> heap_refs {0};

private:
	// DispatchChain generation of the open chain this image's last transition was recorded in
	// (0: recorded outside a chained dispatch, or another barrier path ran since).
	uint64_t m_chain_generation = 0;

	friend struct ImageTestAccess;

	void CopyStencilWithBuffer(Image& source, const vk::ImageCopy& region, Buffer& scratch,
	                           vk::CommandBuffer command);
	[[nodiscard]] static uint32_t             CopyRows(uint64_t row_size, uint32_t rows,
	                                                   uint64_t capacity) noexcept;
	[[nodiscard]] static std::pair<uint32_t, uint32_t>
	SanitizeCopyLayers(const Image& source, const Image& destination, uint32_t depth);
	Image& ResolveScratch(const Image& source, vk::Extent3D extent, uint32_t layers);

	GraphicContext&   m_graphics;
	CommandScheduler& m_scheduler;
	uint64_t          m_maybe_cpu_hash  = 0;
	bool              m_cpu_dirty       = false;
	bool              m_maybe_cpu_dirty = false;
	bool              m_gpu_modified    = false;
	bool              m_buffer_modified = false;
	// The single-sample image a resolve between two formats goes through (Resolve).
	std::unique_ptr<Image> m_resolve_scratch;
};

namespace ImageOps {

void                                 Validate(const ImageInfo& info);
[[nodiscard]] Prospero::BufferFormat RenderTargetTransferFormat(uint32_t bytes_per_element);

} // namespace ImageOps

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_IMAGE_H_
