#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TEXTURECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TEXTURECACHE_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/guestMemory.h"
#include "kernel/memory.h"
#include "common/lruCache.h"
#include "common/slotVector.h"
#include "common/smallVector.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/regionManager.h"
#include "graphics/host_gpu/renderer/cache/imagePresence.h"
#include "graphics/host_gpu/renderer/cache/multiLevelPageTable.h"
#include "graphics/host_gpu/renderer/cache/refreshProf.h"
#include "graphics/host_gpu/renderer/image/blitHelper.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/image/tiler.h"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_set>
#include <vector>

#if defined(KYTY_FEX_CAPTURE_FIXTURE)
namespace GuestFixtures { inline void WatchLoadTextureRendererContracts(); }
#endif

namespace Libs::Graphics {

struct GraphicContext;
class Buffer;
class BufferCache;
class CommandBuffer;
class CommandScheduler;
class RenderExecutor;
class TextureCache;
struct TextureCacheTestAccess;

namespace BcAlias {
[[nodiscard]] bool Matches(const ImageInfo& requested, const ImageInfo& cached);
[[nodiscard]] bool Publish(TextureCache& cache, Image& image);
void Resolve(TextureCache& cache, ImageId cached, ImageId merged);
} // namespace BcAlias

struct GuestCmaskClear {
 LibKernel::Memory::DirectCpuLease keys,auxiliary;
 ImageInfo source;
 ImageViewInfo view;
 std::vector<uint8_t> bytes,auxiliary_bytes;
 vk::ClearColorValue clear{};
 bool ready=false;
 [[nodiscard]] bool Matches(const ImageInfo& info,const ImageViewInfo& candidate) const;
};
class TextureCache {
public:
	enum class BindingType : uint8_t { Texture, Storage, RenderTarget, DepthTarget, VideoOut };

	struct ImageDesc {
		ImageInfo     info;
		ImageViewInfo view_info;
		BindingType   type = BindingType::Texture;
		bool          heap = false; // PS5: resolved for a resident image heap.
        const GuestCmaskClear* guest_cmask=nullptr;
		bool          guest_sampled_snapshot = false;
	};

	TextureCache(GraphicContext& graphics, CommandScheduler& scheduler, PageManager& page_manager,
	             BufferCache& buffer_cache);
	~TextureCache();
	KYTY_CLASS_NO_COPY(TextureCache);

	// What MaterializeColorClear did: the return it took, its effects and (SameCheck, Checked) the
	// check it found stored or (Plain) the runs it read, with `codes` (slices 0-3) when `quiet`.
	struct ColorClearResult {
		enum Path : uint8_t { NoMeta, NoRange, NoMip, SameCheck, Checked, GpuClear, ReadMemory, Plain };
		Path                   path         = NoMeta;
		bool                   meta_changed = false; // image.info.metadata differed from the description's
		bool                   erased       = false; // a surface metadata entry was removed
		bool                   cleared      = false; // a slice cleared from CPU-read metadata
		bool                   kept         = false; // ReplayColorClear: not run again (nothing to do)
		bool                   quiet        = false; // Plain: at most 4 slices, none read a clear code
		uint32_t               codes        = 0;     // Plain: the code byte read per slice
		Image::ColorClearCheck check;
		[[nodiscard]] bool     Acted() const {
			return meta_changed || erased || cleared || path == Checked || path == GpuClear;
		}
	};
	// What FindImage resolved a description to, kept by the caller next to a description it
	// reuses as is (KYTY_FIND_IMAGE_MEMO). FindImage also leaves its color metadata clear result.
	struct FindImageMemo {
		ImageId          id {};
		uint64_t         epoch = 0;
		ColorClearResult clear;
	};
	// KYTY_FIND_IMAGE_MEMO: 1 (default) reuse a FindImageMemo, 0 off, 2 search anyway and exit if
	// the search does not give the kept image.
	[[nodiscard]] static uint32_t FindImageMemoMode() noexcept;
	// Image::gpu_write_seq of the last image write before the current guest frame.
	[[nodiscard]] uint64_t FrameStartWriteSeq() const noexcept {
		return m_frame_start_write_seq.load(std::memory_order_relaxed);
	}
	// The epoch FindImageMemo entries are kept at (bumped when an image is (un)registered).
	[[nodiscard]] uint64_t ImageIndexEpoch() {
		std::scoped_lock lock {m_lock};
		return m_image_index_epoch;
	}
	// KYTY_TARGET_REUSE: an image a kept search gave, its description as FindImage left it, the
	// view base layer before FindImage offset it and the last color metadata clear result for them.
	struct KeptFind {
		ImageId                 id;
		const ImageDesc*        desc                = nullptr;
		uint32_t                metadata_base_layer = 0;
		const ColorClearResult* clear               = nullptr;
	};
	// What FindImage does besides its search, for searches kept at `epoch`: access tick and LRU
	// touch here, then ReplayColorClear per find. False, with nothing done, when the epoch moved or
	// an image is gone. `keep` (bit per find): the clear would do nothing again (KeepColorClear).
	[[nodiscard]] bool ReplayKeptFinds(std::span<const KeptFind> finds, uint64_t epoch, uint32_t& keep);
	// MaterializeColorClear for a kept find into `result`, unless `keep` and its kept check still
	// holds; `result` may be *find.clear (updated in place).
	void ReplayColorClear(const KeptFind& find, bool keep, ColorClearResult& result);
	// KYTY_TEXTURE_SLOT_MEMO: what FindImage does besides its search, for a texture without color
	// metadata whose search was kept at `epoch`: access tick and LRU touch. False, with nothing done,
	// when the epoch moved, the image is gone or is a stencil plane, or FindImage might have to wait.
	[[nodiscard]] bool ReplayKeptTexture(ImageId id, uint64_t epoch);
	// KYTY_TEXTURE_PREPASS: the same for up to 64 textures under one lock; bit i: texture i was replayed.
	struct KeptTexture {
		ImageId  id {};
		uint64_t epoch = 0;
	};
	[[nodiscard]] uint64_t ReplayKeptTextures(std::span<const KeptTexture> kept);
	// KYTY_TARGET_REUSE=2: the finds whose clear ReplayColorClear would keep (nothing done).
	[[nodiscard]] uint32_t KeptColorClears(std::span<const KeptFind> finds);

	// memo: kept for a description identical to desc (or empty); FindImage fills it.
	[[nodiscard]] ImageId       FindImage(ImageDesc& desc, bool exact_format = false,
	                                      FindImageMemo* memo = nullptr, bool allow_guest_compute_reuse = false);
	void                        UpdateImage(ImageId id);
	[[nodiscard]] ImageId       FindImageFromRange(uint64_t address, uint64_t size,
	                                               bool ensure_valid = true);
	// kept: the view an earlier call gave for this image and view_info (null: look it up).
	[[nodiscard]] vk::ImageView FindTexture(ImageId id, const ImageDesc& desc, vk::ImageView kept = nullptr);
	void ParkGuestSampledImages();
	[[nodiscard]] vk::ImageView FindFirstSampleTexture(ImageId id, const ImageDesc& desc);
	[[nodiscard]] vk::ImageView FindRenderTarget(ImageId id, const ImageDesc& desc);
	// written=false (a native draw that neither writes nor clears depth) keeps a clean image clean: its readback could change
	// D32 values outside [0,1] (FinishGuestDrawResources skips such planes too).
	// stencil_written=false (a plane the HTile draw does not publish) likewise for the stencil association.
	[[nodiscard]] vk::ImageView FindDepthTarget(ImageId id, const ImageDesc& desc, bool written = true, bool stencil_written = true);
	[[nodiscard]] Image&        GetImage(ImageId id) {
		auto& image = m_slot_images[id];
		TouchImage(image);
		return image;
	}
	// `written`: the GPU writes only these levels and layers of a color image; the rest is brought up
	// to date from guest memory first. Null: the whole image.
	void MarkGpuWritten(ImageId id, const ImageSubresourceRange* written = nullptr);
	// Caller has updated both images and validated the copy geometry/format.
	void CopyImageThroughBuffer(ImageId destination, ImageId source);

	// `idle`: set when the cleared image was not bound in this frame or the one before.
	[[nodiscard]] bool ClearImageFromBuffer(CommandBuffer& command, uint64_t address, uint64_t size,
	                                        uint32_t packed_clear, bool* idle = nullptr);
	// `reason`: RefreshProf::Reason of the write, for KYTY_REFRESH_PROF only.
	void               InvalidateMemory(uint64_t address, uint64_t size,
	                                    uint8_t reason = RefreshProf::HostWrite);
	void               InvalidateMemoryFromGPU(uint64_t address, uint64_t size,
	                                           uint8_t reason = RefreshProf::GpuStorage);
	// CP copies and fills: every image the write overlaps, not only one based at `address`.
	// `cleared`: the write repeats a clear (ClearImageFromBuffer) that images of exactly this range
	// hold already.
	void               PrepareBufferWrite(uint64_t address, uint64_t size, uint8_t reason,
	                                      bool cleared = false);
	// Writes a copy into whole levels of one layer of a GPU-written image straight into it, and
	// returns false for any other copy.
	[[nodiscard]] bool CopyToImage(uint64_t address, uint64_t source, uint64_t size);
	[[nodiscard]] bool IsRegionRegistered(uint64_t address, uint64_t size);

	[[nodiscard]] static bool GpuCodeFootprintDisjoint(GuestRange code,GuestRange footprint) noexcept { return code.Valid() && footprint.Valid() && (code.End()<=footprint.address || footprint.End()<=code.address); }
	[[nodiscard]] static bool GuestVideoOutColorFootprint(const ImageInfo& info,GuestRange target) noexcept {
		return target.Valid() && info.data==target && info.type==Prospero::ImageType::kColor2D && info.samples==1 &&
		       info.resources.levels==1 && info.resources.layers==1 && !info.HasMetadata() && !info.HasStencil() &&
		       info.metadata.compression==VideoOutCompression::Uncompressed;
	}
	// `clean_registered`: an image without GPU-only bytes over the data passes; metadata and stencil footprints still refuse.
	// `clean_stencil`: an image without GPU-only bytes passes over its stencil plane.
	// `gpu_resident`: an image whose data is exactly the range passes, GPU-modified or not, and a stencil plane that is exactly the
	// range passes. No caller passes either in this build.
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus TryGpuCodeClean(uint64_t address,uint64_t size,bool* retired_video_out=nullptr,bool clean_registered=false,bool clean_stencil=false,bool gpu_resident=false) {
		using S=LibKernel::Memory::DirectCpuStatus;
		std::unique_lock lock(m_lock,std::try_to_lock);
		if (!lock.owns_lock()) return S::RetryAuthority;
		if (!GuestRange{address,size}.Valid()) return LibKernel::Memory::GpuCodeRefuse("texture.range","address,size",{address,size},nullptr,nullptr,S::CoherenceUnavailable);
		if (m_high_image_slot>4096) return LibKernel::Memory::GpuCodeRefuse("texture.image_cap","address,size,high_slot,limit",{address,size,m_high_image_slot,4096},nullptr,nullptr,S::CoherenceUnavailable);
		const auto surface_count=m_surface_metas.size();
		if (surface_count>4096) return LibKernel::Memory::GpuCodeRefuse("texture.surface_cap","address,size,count,limit",{address,size,surface_count,4096},nullptr,nullptr,S::CoherenceUnavailable);
		const GuestRange code {address,size};
		for (const auto& [base,metadata]:m_surface_metas) {
			if (metadata.kind==ImageMetadataKind::None) return LibKernel::Memory::GpuCodeRefuse("texture.metadata_none","address,size,base",{address,size,base},nullptr,nullptr,S::CoherenceUnavailable);
			if (!GpuCodeFootprintDisjoint(code,{base,metadata.size})) return LibKernel::Memory::GpuCodeRefuse("texture.surface_footprint","address,size,base,metadata_size",{address,size,base,metadata.size},nullptr,nullptr,S::CoherenceUnavailable);
		}
		bool clean=true;
		ImageId video_out_image{};
		m_slot_images.ForEach([&](ImageId id,const Image& image) {
			if (!image.registered) return;
			if (!GpuCodeFootprintDisjoint(code,image.info.data)) {
				const bool video_out=retired_video_out && !video_out_image && image.usage.video_out &&
				                     !image.usage.render_target && !image.usage.storage && !image.IsGpuModified() &&
				                     !image.IsBufferModified() && !image.binding.is_bound && !image.binding.is_target &&
				                     image.heap_refs.load(std::memory_order_relaxed)==0 && GuestVideoOutColorFootprint(image.info,code);
				if (video_out) video_out_image=id;
				else if (clean_registered && !image.IsGpuModified()) {}
				else if (gpu_resident && image.info.data==code) {}
				else { clean=false; LibKernel::Memory::GpuCodeRefuse("texture.data_footprint","address,size,footprint_address,footprint_size",{address,size,image.info.data.address,image.info.data.size},nullptr,nullptr,S::CoherenceUnavailable); }
			}
			if (image.info.HasMetadata() && !GpuCodeFootprintDisjoint(code,image.info.metadata.range)) { clean=false; LibKernel::Memory::GpuCodeRefuse("texture.metadata_footprint","address,size,footprint_address,footprint_size",{address,size,image.info.metadata.range.address,image.info.metadata.range.size},nullptr,nullptr,S::CoherenceUnavailable); }
			if (image.info.HasStencil() && !GpuCodeFootprintDisjoint(code,image.info.stencil) && !(clean_stencil && !image.IsGpuModified()) && !(gpu_resident && image.info.stencil==code)) { clean=false; LibKernel::Memory::GpuCodeRefuse("texture.stencil_footprint","address,size,footprint_address,footprint_size",{address,size,image.info.stencil.address,image.info.stencil.size},nullptr,nullptr,S::CoherenceUnavailable); }
		});
		// Recreate the target from backing: a previously unmapped CPU alias can leave this copy stale.
		if (clean && video_out_image) {
			DeleteImage(video_out_image);
			*retired_video_out=true;
		}
		return clean ? S::Ready : S::CoherenceUnavailable;
	}
	[[nodiscard]] bool IsMeta(uint64_t address);
	[[nodiscard]] bool IsMetaCleared(uint64_t address, uint32_t slice);
	[[nodiscard]] bool ClearMeta(uint64_t address);
	// One bound buffer of a compute dispatch that may be a metadata clear.
	struct MetaClearTarget {
		uint64_t address = 0;
		uint64_t size    = 0; // bytes the binding reaches
		bool     written = false;
	};
	// Marks every written target's metadata cleared only if every written target is metadata and
	// no read-only one is, and at least one is written; otherwise changes nothing. Returns true
	// (the dispatch can be dropped) only when, in addition, every written target covers whole
	// HTile layers of the depth image that owns it: the recorded range is the last bound view's,
	// so a real clear may be larger or smaller, and a write past the layers reaches reused memory.
	[[nodiscard]] bool ClearMetaSurfaces(std::span<const MetaClearTarget> targets);
	[[nodiscard]] bool TouchMeta(uint64_t address, uint32_t slice, bool is_clear);
	// A write into the HTile of an evicted depth image: its kept clear state no longer holds.
	void DropEvictedClears(uint64_t address, uint64_t size);
	// Applies the pending HTile clears of layers [base_layer, base_layer + layer_count) of a depth
	// target and forgets them. True when every layer was pending: the caller clears the whole view
	// at load. Otherwise the pending layers are cleared here, with `aspects` (none: only forgotten).
	// `load_clear` false (the pass renders fewer layers than the view): never a load clear, which
	// could reach the layers the pass does not render; pending layers are always cleared here.
	[[nodiscard]] bool ConsumeMetaClears(CommandBuffer& command, ImageId id, uint32_t base_layer,
	                                     uint32_t layer_count, vk::ImageAspectFlags aspects,
	                                     const vk::ClearDepthStencilValue& clear, bool load_clear);

    const char* PrepareSetFlipMemory(std::span<const LibKernel::Memory::AgcSetFlipView> views,bool invalidate);
    const char* WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect);
    const char* WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect);
    static constexpr char kGuestPlanRetry[]="guest-plan-retry";
    static const char* PlanGuestCmaskClear(const ImageDesc& desc,GuestCmaskClear& plan);
    static const char* PlanGuestDccZeroClear(const ImageDesc& desc,uint64_t cmask_address,uint64_t cmask_size,GuestCmaskClear& plan);
    static bool GuestCmaskClearCurrent(const GuestCmaskClear& plan);
    // Biased resources: a read-only single-sample DCC color image of one level, with a valid metadata range, is admissible (nullptr).
    static const char* GuestDccReadRefusal(const ImageInfo& info,bool written) noexcept;
    // Biased resources without metadata: a single-sample image with no stencil, color or read-only depth, is admissible (nullptr).
    static const char* GuestImageShapeRefusal(const ImageInfo& info,bool written) noexcept;
    // Every key 0xff (uncompressed, no clear code): the data holds the complete image, which binds without metadata.
    static bool GuestDccUncompressed(std::span<const uint8_t> keys) noexcept;
    // The brief texture lock of a native publication waits 100 ms instead of 1 ms on this thread.
    static void PatientLocks(bool patient) noexcept;
    // The color key shape the DirectCpu plans admit (PlanGuestCmaskClear, PlanGuestDccZeroClear), or why not.
    static const char* ResidentColorKeysShape(const ImageDesc& desc,uint64_t cmask_address,uint64_t cmask_size);
    static bool GuestDccRegisterClear(std::span<const uint8_t> keys) noexcept;
    // Every key the same constant code a texture decodes (0x00/0x40/0x80/0xc0 for this view format): the image is that clear color.
    static bool GuestDccConstantClear(const ImageDesc& desc,std::span<const uint8_t> keys,vk::ClearColorValue& clear);
    // Clears the bound image on the host only and leaves it clean; the guest keys stay, so every bind under them clears again.
    void ClearGuestDccConstant(ImageId id,const ImageDesc& desc,const vk::ClearColorValue& color);
    // Diagnostic only: the last CB clear word of a biased color target described with this DCC range.
    static void NoteGuestDccClear(uint64_t dcc_address,uint64_t clear_word);
    static bool LastGuestDccClear(uint64_t dcc_address,uint64_t& clear_word);
    // DCC ranges whose sampled image was cleared on the host only (constant keys): their raw guest data is stale.
    static void NoteGuestDccHostClear(uint64_t dcc_address);
    static bool GuestDccHostCleared(uint64_t dcc_address);
    void PublishGuestCmaskClear(GuestCmaskClear& plan);
    // False, publishing nothing, when no image in the lease was written by the draw.
    bool DownloadGuestDraw(const LibKernel::Memory::DirectCpuLease& lease, std::span<const uint8_t> before={}, std::span<uint8_t> staged={});
    // Empty staged slots leave their attachments untouched. The commit remains with the caller.
    void StageGuestDrawReadbacks(std::span<const LibKernel::Memory::DirectGpuDrawAttachment> planes, std::span<std::vector<uint8_t>> staged, const LibKernel::Memory::DirectCpuLease& metadata);
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus GuestComputeClean(uint64_t address,uint64_t size,bool retry_lock=false);
 // UnmapMemory over these tracker pages would free only images with no metadata key, stencil association or HTile state.
 // GPU-only bytes are not checked: the caller publishes or refuses them.
 // inside_pages: also every image of those pages lies inside them (a publication past them is refused).
 [[nodiscard]] bool NativeYieldContained(uint64_t address,uint64_t size,bool inside_pages=false);
 // Prints the images over [address,address+size) a scope check found GPU-only (bounded by the caller).
 void TraceScopeDirtyImages(uint64_t address,uint64_t size);
 void DownloadGuestCompute(uint64_t address,uint64_t size,uint64_t publish_address,LibKernel::Memory::DirectGpuResourceBatch& owner);
 [[nodiscard]] bool CanBatchGuestComputeDownload(uint64_t address,uint64_t size);
 GuestRange RecordGuestComputeDownload(uint64_t address,uint64_t size,uint64_t publish_address,const LibKernel::Memory::DirectGpuResourceBatch& owner,Buffer& result,ImageId mip_image={},uint32_t mip_level=0);
 void CompleteGuestComputeDownload(uint64_t address,uint64_t size);
 // Residency admission: no other image over this one's bytes is GPU-modified. No caller in this build.
 [[nodiscard]] bool NativeWriterAlone(ImageId id);
 // GPU thread. Records the download of every GPU-modified image over the range. False when m_lock stays busy, when `may_record`
 // is false and such an image is found, when another GPU-modified image overlaps one of them, whatever the write order, or when
 // one cannot be downloaded (downloads already recorded stay). After the scope and overlap checks, a nonempty selection
 // allocates write_failed for deferred backing failures. A refusal sets cause if supplied and updates object only when a
 // nonempty range is available.
 [[nodiscard]] bool RecordNativePublication(uint64_t address,uint64_t size,bool may_record,std::shared_ptr<std::atomic<bool>>& write_failed,const char** cause=nullptr,GuestRange* object=nullptr);
 // After the recorded downloads landed: the images over the range are marked as holding no GPU-only bytes.
 void FinishNativePublication(uint64_t address,uint64_t size);
 // Any thread: an image over the range may hold GPU-only bytes (nullopt: m_lock stayed busy).
 [[nodiscard]] std::optional<bool> HasGpuModifiedImage(uint64_t address,uint64_t size);
 // The whole ranges of those images, each downloaded whole by a publication (nullopt: m_lock stayed busy).
 [[nodiscard]] std::optional<std::vector<GuestRange>> GpuModifiedImageRanges(uint64_t address,uint64_t size);
 // The GPU-only stencil planes of the depth images over a region, wherever they lie (nullopt: busy).
 [[nodiscard]] std::optional<std::vector<GuestRange>> GpuModifiedStencilPlanes(uint64_t address,uint64_t size);
 [[nodiscard]] bool KeepGuestComputeImage(uint64_t address,uint64_t size,std::unique_ptr<Buffer>& postimage);
	// save: writes GPU-written images back first. Returns whether one was recorded: finish before the memory goes away.
	bool UnmapMemory(uint64_t address, uint64_t size, bool retired = false, bool save = false);
	void ProcessDownloadImages();
	// GPU thread, between submissions (GPU capture): downloads every GPU-modified image that can
	// be downloaded to guest memory, oldest GPU write first, and waits for it.
	void DownloadGpuModified(std::vector<GpuCapture::Unpublished>* skipped = nullptr,
	                         std::vector<GpuCapture::Published>*   written = nullptr);
	// GPU thread, GPU capture replay: `width` x `height` RGBA8 box-filtered thumbnail of mip 0, layer 0 of the
	// newest GPU-written single-sample color target starting at `address` within `size` bytes (blit to RGBA8,
	// then averaged on the CPU). False when there is none or its format cannot be blitted.
	[[nodiscard]] bool Thumbnail(uint64_t address, uint64_t size, uint32_t width, uint32_t height,
	                             std::vector<uint8_t>& rgba);
	// A GL2 writeback makes the queued GPU-written images visible to the CPU; returns whether a
	// download was recorded.
	[[nodiscard]] bool WriteBackImages();
	// The tick of the latest write-back pending over the range's pages, or 0 when none is.
	[[nodiscard]] uint64_t WriteBackTick(uint64_t address, uint64_t size);
	void RunGarbageCollector();
	// GPU thread, between packets: replaced images wait for the GPU outside the garbage collector's
	// account; past a quarter of its pressure level, waits for the GPU and releases them.
	void ReleaseRetiredImages();
	struct RetiredReleases {
		std::atomic<uint64_t> count       = 0;
		std::atomic<uint64_t> max_pending = 0; // bytes
		std::atomic<uint64_t> wait_us     = 0;
	};
	[[nodiscard]] const RetiredReleases& GetRetiredReleases() const noexcept { return m_retired_releases; }
	// The calling thread holds m_lock (see TrackingSpinLock::HeldBySelf).
	[[nodiscard]] bool LockHeldBySelf() const noexcept { return m_lock.HeldBySelf(); }

private:
	struct MetaDataInfo {
		uint64_t size=0;
		ImageMetadataKind kind=ImageMetadataKind::None;
		// PS5 DB_DEPTH_VIEW encodes 13-bit base and last array-slice indices.
		std::bitset<8192> clear_mask;
		// Guest depth surface last bound with this HTile. One surface can use several HTile
		// allocations, such as depth-only and depth-stencil variants.
		uint64_t depth_address = 0;
	};

	struct OverlapResult {
		ImageId image;
		int32_t mip   = -1;
		int32_t layer = -1;
	};

	// A recorded image download whose guest pages stay inaccessible until it lands.
	struct WriteBack {
		GuestRange range;
		uint64_t   tick;
	};

	// PS5: guest addresses span 44 bits, so an entry keeps the whole image address.
	struct BucketEntry {
		uint64_t address;
		uint32_t size;
		ImageId  id;

		[[nodiscard]] bool Overlaps(uint64_t addr, size_t size) const noexcept {
			return address < addr + size && addr < address + this->size;
		}
	};

	struct alignas(64) Bucket {
		Common::SmallVector<BucketEntry, 3, uint32_t> entries;
	};
	static_assert(sizeof(Bucket) == 64);

	using ImagePageTable = MultiLevelPageTable<Bucket, 20, 44, 14>;
	// FindImagesInRegion results (fork callers keep their own copy of the list).
	using ImageIds       = InlinePageOwnerList<ImageId, 16>;

	// Callers pass a nonempty, valid guest range.
	template <typename Func>
	static void ForEachPage(uint64_t address, size_t size, Func&& func) {
		static constexpr bool RETURNS_BOOL =
		    std::is_same_v<std::invoke_result_t<Func, uint64_t>, bool>;
		const uint64_t page_end = (address + size - 1) >> ImagePageTable::kPageBits;
		for (uint64_t page = address >> ImagePageTable::kPageBits; page <= page_end; ++page) {
			if constexpr (RETURNS_BOOL) {
				if (func(page)) {
					break;
				}
			} else {
				func(page);
			}
		}
	}

	// The walks below iterate the page entries in place: func must not insert, register,
	// unregister or free images. Caller holds m_lock.

	// Calls func once per image overlapping the region, from the first page both share; a func
	// returning true stops the walk.
	template <typename Func>
	void ForEachImageInRegion(uint64_t address, size_t size, Func&& func) {
		static constexpr bool BOOL_BREAK =
		    std::is_same_v<std::invoke_result_t<Func, ImageId, Image&>, bool>;
		ImagePageTable::PageRange pages {};
		if (!ImagePageTable::TryGetPageRange(address, size, pages)) {
			return;
		}
		const uint64_t first_page = address >> ImagePageTable::kPageBits;
		ForEachPage(address, size, [&](uint64_t page) {
			const auto* bucket = m_image_page_table.Find(page);
			if (bucket == nullptr) {
				if constexpr (BOOL_BREAK) {
					return false;
				} else {
					return;
				}
			}
			for (const auto& entry: bucket->entries) {
				const uint64_t base_page = entry.address >> ImagePageTable::kPageBits;
				if (page != std::max(first_page, base_page)) {
					continue;
				}
				if (!entry.Overlaps(address, size)) {
					continue;
				}
				Image& image = m_slot_images[entry.id];
				if constexpr (BOOL_BREAK) {
					if (func(entry.id, image)) {
						return true;
					}
				} else {
					func(entry.id, image);
				}
			}
			if constexpr (BOOL_BREAK) {
				return false;
			}
		});
	}

	// Calls func for each image registered at address.
	template <typename Func>
	void ForEachImageWithAddress(uint64_t address, Func&& func) {
		const auto* bucket = m_image_page_table.Find(address >> ImagePageTable::kPageBits);
		if (bucket == nullptr) {
			return;
		}
		for (const auto& entry: bucket->entries) {
			if (entry.address == address) {
				func(entry.id, m_slot_images[entry.id]);
			}
		}
	}

	// HTile clear state of a depth image the garbage collector freed: the image comes back with it.
	struct EvictedClear {
		GuestRange        depth;
		GuestRange        htile;
		std::bitset<8192> clear_mask;
	};

	[[nodiscard]] ImageId     InsertImage(const ImageInfo& info);
	[[nodiscard]] bool        ReleaseIdleImages(GuestRange requested);
	void                      RegisterImage(ImageId id);
	void                      UnregisterImage(ImageId id);
	void                      DeleteImage(ImageId id, bool retired = false);
	void                      FreeImage(ImageId id, bool retired = false);
	// Frees an idle image whose contents are in guest memory and keeps its HTile clear state.
	void                      EvictImage(ImageId id);
	void                      EraseEvictedClears(const GuestRange& htile);
	void                      ReleaseFirstSample(Image& image);
	void                      DeferImageRelease(ImageId id, uint64_t size);
	// Inline: ~300 000 calls per frame in a level, nearly all within a tick that already touched the image.
	void TouchImage(Image& image) {
		if (image.registered) {
			m_lru_cache.TouchOnce(image.lru_id, m_gc_tick, image.lru_touch_tick);
		}
	}
	void                      TrackImage(ImageId id);
	void                      UntrackImage(ImageId id);
	// Stops watching [address, track_addr_end): the watch keeps its prefix below address.
	void                      UntrackImageFrom(ImageId id, uint64_t address);
	void                      UntrackImageHead(ImageId id);
	void                      UntrackImageTail(ImageId id);
	// Marks the image CPU dirty if the guest wrote to its untracked head or tail page.
	void                      MarkDirtyIfEdgesModified(Image& image);
	// The same, after settling whether a maybe-dirty GPU-written image was written at all.
	void                      ResolveEdgeWrites(ImageId id, Image& image);
	void                      MarkAsMaybeDirty(ImageId id, Image& image);
	void                      TrackImageDownload(ImageId id, Image& image);
	[[nodiscard]] static bool SameBacking(const ImageInfo& cached, const ImageInfo& requested,
	                                      bool exact_format);
	[[nodiscard]] static BindingType UploadBinding(const Image& image);

	// Caller holds m_lock; it also serializes the per-image query epoch.
	[[nodiscard]] ImageIds      FindImagesInRegion(uint64_t address, uint64_t size) const;
	// FindImagesInRegion over the tracker pages of the range (images sharing a page). Caller holds m_lock.
	[[nodiscard]] ImageIds      FindImagesInPages(uint64_t address, uint64_t size) const;
	// InvalidateMemory with m_lock held.
	void                        InvalidateMemoryLocked(uint64_t address, uint64_t size, uint8_t reason);
	// FindImagesInRegion(address, size) through a small cache of recent results, valid
	// while no image is (un)registered (m_image_index_epoch). Caller holds m_lock.
	[[nodiscard]] const std::vector<ImageId>& FindImageCandidates(uint64_t address, uint64_t size);
	// KYTY_TEXTURE_ADDR_INDEX: 1 (default) answer a search from the images registered at its address
	// when the full candidate scan could not do anything else, 0 off, 2 compare with the full search.
	[[nodiscard]] static uint32_t TextureAddrIndexMode() noexcept;
	// The image the full search of FindImageLocked would give, from the images registered at the
	// description's address, or an empty id when that search could alias, insert or free (it must run).
	// Read-only. Caller holds m_lock.
	[[nodiscard]] ImageId FindImageByAddress(const ImageDesc& desc, bool exact_format) const;
	// A stencil descriptor naming the plane associated with image (its depth owner supplies the image).
	[[nodiscard]] bool IsStencilPlaneOf(const Image& image, const ImageDesc& desc) const;
	// Registered single-sample images per BcAlias class (block or not, tile mode, bytes per block):
	// no cached image can BcAlias::Matches a description whose opposite class is empty.
	static constexpr uint32_t kAliasTiles = 32, kAliasBytes = 17;
	[[nodiscard]] static int32_t AliasClassSlot(const ImageInfo& info, bool block) noexcept;
	void                         CountAliasClass(const ImageInfo& info, int32_t delta) noexcept;
	[[nodiscard]] bool           NoAliasPossible(const ImageInfo& requested) const noexcept;
	[[nodiscard]] OverlapResult ResolveOverlap(const ImageInfo& requested, BindingType binding,
	                                           ImageId cached, ImageId merged, bool exact_format,
	                                           bool heap);
	// Sets keep_both instead of recreating when the new description may sit beside the cached one.
	[[nodiscard]] ImageId       ResolveDepthOverlap(const ImageInfo& requested, BindingType binding,
	                                                ImageId cached, bool& keep_both);
	// The requested description may stay beside cached: both would only mirror the guest bytes.
	[[nodiscard]] bool          KeepBeside(Image& cached, const ImageInfo& requested,
	                                       BindingType binding);
	// A GPU write makes image the only current description: frees its guest siblings.
	void                        DropGuestSiblings(Image& image);
	// KYTY_IMAGE_CHURN_OPT=2: compares image's native contents with its guest bytes on the GPU.
	void                        VerifyGuestMirror(Image& image, const char* where);
	[[nodiscard]] ImageId       ExpandImage(const ImageInfo& info, ImageId source);
	// A replacement that does not contain the retired image's subresources starts from guest
	// memory after the retired image's GPU bytes are published there; false keeps the copy path.
	[[nodiscard]] bool          RetireThroughGuestMemory(ImageId replacement, ImageId retired);
	// Writes the GPU-written stencil planes of depth back to guest memory where possible.
	void                        PublishStencil(const Image& depth);
	[[nodiscard]] bool          HasGpuModifiedStencil(const Image& depth) const;
	// `view` (texture lookups): KYTY_REFRESH_SKIP_SAME may keep the native image (DeferRefresh).
	void                        RefreshImage(ImageId id, const ImageViewInfo* view = nullptr, bool guest_sampled_snapshot = false);
 void TryReuseGuestComputeImage(const ImageDesc& desc);
	[[nodiscard]] bool          CanSnapshotGuestSampledImage(const ImageInfo& info);
	[[nodiscard]] Buffer*       SnapshotGuestSampledImage(ImageId id);
	void                        TryReuseGuestSampledImage(const ImageDesc& desc);
	[[nodiscard]] bool          DeferRefresh(Image& image, const ImageViewInfo& view);
	ColorClearResult            MaterializeColorClear(ImageId id, const ImageDesc& desc,
	                                                uint32_t metadata_base_layer);
	// KYTY_TARGET_REUSE: MaterializeColorClear would do nothing again for `find` (caller holds m_lock;
	// then KeptClearHolds, without m_lock: a kept check needs its runs still GPU-modified, a quiet
	// Plain read its runs not GPU-modified and the same code bytes, touched as the read would).
	[[nodiscard]] bool          KeepColorClear(const KeptFind& find);
	[[nodiscard]] bool          KeptClearHolds(const ColorClearResult& kept);
	void                        InitializeImage(ImageId id, uint32_t first_layer = 0, bool guest_sampled_snapshot = false);
	// `dcc_as_plain` (GPU capture): a compressed video-out image is written as if every DCC block
	// were uncompressed, the layout the cache itself uploads for DCC targets.
	[[nodiscard]] bool          CanDownload(const Image& image, bool dcc_as_plain = false) const;
	[[nodiscard]] bool          CanDownloadStencil(const Image& plane) const;
	void UploadImage(Image& image, const ImageInfo& range, uint32_t first_layer, Buffer& source,
	                 uint64_t source_offset);
	void DownloadImage(Image& image, Buffer& destination, uint64_t destination_offset,
	                   uint64_t destination_size, uint32_t levels,const char* cpu_access=nullptr,uint32_t first_level=0);
	void DownloadDepth(Image& image, Buffer& destination, uint64_t destination_offset);
	// The stencil aspect of a stencil association (`depth_id`), in its guest plane layout.
	void DownloadStencil(Image& plane, Buffer& destination, uint64_t destination_offset,const char* cpu_access=nullptr);
	// The levels and layers written order raw/BC alias publishes (KYTY_TEXCACHE_OVERLAP_INVALIDATE).
	void CommitGpuWrite(Image& image, uint32_t base_level = 0, uint32_t level_count = UINT32_MAX,
	                    bool all_layers = true);
	// Caller holds m_lock. Volume layer ranges select depth slices.
	void ClearImage(CommandBuffer& command, ImageId id, vk::Format format,
	                const vk::ImageSubresourceRange& range, const vk::ClearValue& clear);
	// Caller holds m_lock and ends rendering. Begins rendering `layers` layers of one color mip
	// through a `format` view, clearing them or, when `clear` is null, loading them; returns the
	// render area.
	vk::Rect2D BeginColorRendering(Image& image, vk::Format format, uint32_t level,
	                               uint32_t layer, uint32_t layers, const vk::ClearValue* clear,
	                               vk::CommandBuffer command);
	void RefreshCopySource(ImageId id);
	[[nodiscard]] bool CopyD16(Image& destination, Image& source);
	void               CopyImage(ImageId destination, ImageId source);
	// The depth image's stencil plane record covering exactly range, or none.
	[[nodiscard]] ImageId FindStencilPlane(const Image& depth, GuestRange range) const;
	void                  CopyStencil(ImageId destination, ImageId source);
	[[nodiscard]] ImageId AssociateStencil(ImageId depth, GuestRange stencil);
	void CopyImageMip(ImageId destination, ImageId source, uint32_t mip, uint32_t layer);
	void ValidateImageDesc(const ImageDesc& desc) const;
	// Moves desc's view to where its data starts inside `image`, a larger image found for it.
	static void OffsetView(ImageDesc& desc, const Image& image);
	ImageId FindImageLocked(CommandBuffer& command, ImageDesc& desc, bool exact_format,
	                        FindImageMemo* memo, bool allow_guest_compute_reuse = false);
	void    WaitAliasPublishes(GuestRange range);

	// `staging`: a mapped download buffer of at least the image size, used instead of the reusable one.
	// `capture` (GPU capture publish): also stencil associations and compressed video-out images.
	// `trap`: guest accesses to the image pages wait until the data lands (always with storage readback).
	// `write_failed`: set when the deferred backing write fails (else that failure is only logged).
	[[nodiscard]] bool DownloadImageMemory(ImageId id, Buffer* staging = nullptr, bool capture = false, const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>& writer = {}, const std::shared_ptr<std::atomic<bool>>& write_failed = {},
	                                       bool trap = false);
	// ClearMetaSurfaces, under m_lock.
	[[nodiscard]] bool IsHtileLayerWrite(uint64_t address, uint64_t depth_address, uint64_t size);
	static void        NoteComputeMetaClear(bool accepted, std::span<const MetaClearTarget> targets);
	// Write-back of an image about to be freed: nothing watches its pages after the free, so guest
	// accesses wait (trapped) until the older image bytes land instead of being replaced by them.
	[[nodiscard]] bool DownloadEvictedImage(ImageId id);
    [[nodiscard]] ImageId RecordGuestDrawDownload(const LibKernel::Memory::DirectCpuLease& lease, Buffer& result, std::span<const uint8_t> before);
    void CompleteGuestDrawDownload(ImageId selected, const LibKernel::Memory::DirectCpuLease& lease, Buffer& result, std::span<uint8_t> staged);
	// `written_back_only`: only the images whose shader writes a GL2 writeback writes back, trapped.
	[[nodiscard]] bool DownloadQueuedImages(bool written_back_only = false);
	// Shader writes reach guest memory at GL2 writebacks for guest-linear images, which the CPU reads
	// as plain memory (e.g. a render target copied out for a JPEG encoder), and for every image with
	// the storage readback option.
	[[nodiscard]] bool WritesBackStorage(const ImageInfo& info) const noexcept {
		return m_readback_storage_images || !info.IsTiled();
	}

	GraphicContext&                                   m_graphics;
	CommandScheduler&                                 m_scheduler;
	// KYTY_TC_LOCK_ORDER: never wait for priority operations under m_lock (they take it to deliver labels).
	TrackingSpinLock                                  m_lock;
	PageManager&                                      m_page_manager;
	BlitHelper                                        m_blit_helper;
	TileManager                                       m_tiler;
	BufferCache&                                      m_buffer_cache;
	Common::SlotVector<Image>                         m_slot_images;
 struct GuestComputeImageMirror {
  ImageId id;
  std::unique_ptr<Buffer> postimage;
 };
 GuestComputeImageMirror m_guest_compute_image_mirror;
 struct GuestSampledImageMirror {
  ImageId id;
  std::unique_ptr<Buffer> bytes;
  bool parked=false;
 };
 std::vector<GuestSampledImageMirror> m_guest_sampled_images;
	uint32_t m_high_image_slot=0;
	ImagePageTable                                    m_image_page_table;
	ImagePresence                                     m_image_presence; // the images of m_image_page_table
	Common::LeastRecentlyUsedCache<ImageId, uint64_t> m_lru_cache;
	std::unordered_set<ImageId>                       m_download_images;
	std::mutex                                        m_write_back_mutex;
	std::vector<WriteBack>                            m_write_backs;
	std::atomic<uint32_t>                             m_trapped_write_backs = 0; // of freed images
	std::map<uint64_t, MetaDataInfo>                  m_surface_metas;
	std::map<uint64_t, EvictedClear>                  m_evicted_clears; // by HTile address, disjoint; also in m_image_presence
	uint64_t                                          m_total_used_memory  = 0;
	std::atomic<uint64_t>                             m_retired_memory     = 0; // images whose release waits for the GPU
	uint64_t                                          m_retired_floor      = 0; // GPU thread: what the last wait left
	RetiredReleases                                   m_retired_releases;       // written by the GPU thread
	uint64_t                                          m_trigger_gc_memory  = 0;
	uint64_t                                          m_pressure_gc_memory = 1536ull * 1024 * 1024;
	uint64_t         m_critical_gc_memory     = 3ull * 1024 * 1024 * 1024;
	uint64_t         m_gc_tick                = 0;
	std::atomic<uint64_t> m_frame_start_write_seq {0};
	uint64_t         m_image_index_epoch      = 1;
	struct CandidateCacheEntry {
		uint64_t             address = 0;
		uint64_t             size    = 0;
		uint64_t             epoch   = 0;
		std::vector<ImageId> ids;
	};
	std::array<CandidateCacheEntry, 64> m_candidate_cache;
	std::array<uint32_t, 2 * kAliasTiles * kAliasBytes> m_alias_class_count {};
	bool             m_readback_linear_images = false;
	bool             m_readback_tiled_images  = false;
	bool             m_readback_storage_images = false;
	bool             m_fill_clear_d16          = false; // KYTY_FILL_CLEAR_D16 (default on, =0 off): buffer fills clear D16 images
	// KYTY_DEPTH_CLEAR_SKIP_UPLOAD (default on, =0 off): a depth-only clear of a whole depth/stencil
	// image skips the pending guest upload, which writes only the depth plane the clear replaces.
	bool             m_depth_clear_skip_upload = false;

	friend struct TextureCacheTestAccess;
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
	friend void ::GuestFixtures::WatchLoadTextureRendererContracts();
#endif
	friend class BufferCache;
 [[nodiscard]] bool MatchesBorrowedGuestImage(ImageId id,const ImageDesc& desc) const;
 [[nodiscard]] bool CanBorrowRetainedGuestImage(const ImageDesc& desc);
	friend class RenderExecutor;
	friend class RenderContext;
	friend class ImageHeap;
	friend bool BcAlias::Matches(const ImageInfo&, const ImageInfo&);
	friend bool BcAlias::Publish(TextureCache&, Image&);
	friend void BcAlias::Resolve(TextureCache&, ImageId, ImageId);
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_TEXTURECACHE_H_
