#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/guestMemory.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/dispatchChainPolicy.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/renderer/uploadHeadPolicy.h"
#include "graphics/host_gpu/renderer/upscaler/upscaler.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#if defined(KYTY_FEX_TEST_HOOKS)
namespace GuestFixtures { inline void WatchLoadTextureRendererContracts(); }
#endif

namespace Libs::Graphics {

namespace HW {
class Context;
class UserConfig;
class Shader;
} // namespace HW

struct GraphicContext;
struct VulkanImage;
struct DrawCallInfo;
struct DrawEmitInfo;
struct DrawIndexBufferSource;
class RenderContext;
class CommandScheduler;
class Buffer;
struct RenderExecutorTestAccess;
namespace CpPipeline {
struct DrawRecord;
} // namespace CpPipeline

enum class DrawOffsetSource : uint8_t {
	DrawState,
	IndirectArgs,
};

// Nonzero address: the GPU reads count Vulkan indirect draw records, stride bytes apart.
// Indirect mesh draws may read their records from a task shader (KYTY_MESH_INDIRECT_GPU unset
// or 1).
bool MeshIndirectGpuEnabled();
// Whether the next indirect mesh draw reads its records from the task shader (meshIndirectPolicy.h;
// hot-switchable, KYTY_AB_FLAG=mesh_indirect_gpu).
bool MeshIndirectGpuDue();
// GPU-written records of patched-offset plain vertex draws are read on the GPU (KYTY_INDIRECT_DRAW_GPU=0: off).
bool IndirectDrawGpuEnabled();
// The same for tessellated draws' local shaders (KYTY_INDIRECT_DRAW_GPU_TESS=0: off).
bool IndirectDrawGpuTessEnabled();
bool DispatchThreadsGpuEnabled();

struct DrawIndirectArgs {
	uint64_t              address = 0;
	uint32_t              count   = 0;
	uint32_t              stride  = 0;
	// The user-data slots the packet patches with each record's bases (mesh draws only).
	ShaderIndirectOffsets offsets;
};

struct DrawIndexArgs {
	uint32_t         index_count         = 0;
	const void*      index_addr          = nullptr;
	uint32_t         instance_count      = 0;
	uint32_t         index_type_and_size = 0;
	int32_t          base_vertex         = 0;
	uint32_t         first_instance      = 0;
	DrawOffsetSource offset_source       = DrawOffsetSource::DrawState;
	// With indirect records, index_count is INDEX_BUFFER_SIZE.
	DrawIndirectArgs indirect;
};

struct DrawAutoArgs {
	uint32_t         vertex_count   = 0;
	uint32_t         instance_count = 0;
	uint32_t         first_vertex   = 0;
	uint32_t         first_instance = 0;
	DrawOffsetSource offset_source  = DrawOffsetSource::DrawState;
	DrawIndirectArgs indirect;
};

struct SubmitInfo {
	static constexpr uint32_t MaxSemaphores = 3;

	std::array<vk::Semaphore, MaxSemaphores>          wait_semaphores {};
	std::array<uint64_t, MaxSemaphores>               wait_ticks {};
	std::array<vk::PipelineStageFlags, MaxSemaphores> wait_stages {};
	std::array<vk::Semaphore, MaxSemaphores>          signal_semaphores {};
	std::array<uint64_t, MaxSemaphores>               signal_ticks {};
	uint32_t                                          num_wait_semaphores   = 0;
	uint32_t                                          num_signal_semaphores = 0;

	void AddWait(vk::Semaphore semaphore, uint64_t tick = 1,
	             vk::PipelineStageFlags stage = vk::PipelineStageFlagBits::eAllCommands) {
		EXIT_IF(semaphore == nullptr || num_wait_semaphores >= MaxSemaphores);
		wait_semaphores[num_wait_semaphores] = semaphore;
		wait_ticks[num_wait_semaphores]      = tick;
		wait_stages[num_wait_semaphores++]   = stage;
	}

	void AddSignal(vk::Semaphore semaphore, uint64_t tick = 1) {
		EXIT_IF(semaphore == nullptr || num_signal_semaphores >= MaxSemaphores);
		signal_semaphores[num_signal_semaphores] = semaphore;
		signal_ticks[num_signal_semaphores++]    = tick;
	}
};

// KYTY_CP_PIPELINE: the back thread reads a draw record's copy of the registers through the same
// CommandBuffer the GPU thread keeps binding to the live ones.
struct RegisterOverride {
	HW::Context*    registers   = nullptr;
	HW::UserConfig* user_config = nullptr;
	HW::Shader*     shaders     = nullptr;
};
inline thread_local RegisterOverride t_register_override;

class ScopedRegisterOverride {
public:
	ScopedRegisterOverride(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders) noexcept
	    : m_previous(t_register_override) {
		t_register_override = {&registers, &user_config, &shaders};
	}
	~ScopedRegisterOverride() { t_register_override = m_previous; }
	ScopedRegisterOverride(const ScopedRegisterOverride&)            = delete;
	ScopedRegisterOverride& operator=(const ScopedRegisterOverride&) = delete;

private:
	RegisterOverride m_previous;
};

// Guest synchronization points seen by the command processors: cache flush and invalidate events,
// releases, acquires, waits, semaphores, flips and CP memory reads or writes. Draws between two of
// them are unordered on the guest GPU, so their buffer writes need no barrier between each other.
inline std::atomic<uint64_t> g_guest_sync_epoch {0};
// KYTY_STREAM_REUSE (streamReusePolicy.h): the packet epoch also advances at every packet that
// drains the CP pipeline and at submission starts (front thread, back idle); kept apart so the
// barrier chaining above keeps its own points. The store epoch advances after emulator stores
// into guest memory (any thread).
inline std::atomic<uint64_t> g_stream_packet_epoch {0};
inline std::atomic<uint64_t> g_stream_store_epoch {0};
inline void                  NoteGuestSync() noexcept {
    g_guest_sync_epoch.fetch_add(1, std::memory_order_relaxed);
    g_stream_packet_epoch.fetch_add(1, std::memory_order_relaxed);
}
[[nodiscard]] inline uint64_t GuestSyncEpoch() noexcept {
	return g_guest_sync_epoch.load(std::memory_order_relaxed);
}
inline void NoteStreamPacket() noexcept {
	g_stream_packet_epoch.fetch_add(1, std::memory_order_relaxed);
}
// Called after the bytes are stored. The range is unused.
inline void NoteGuestStore(uint64_t address = 0, uint64_t size = UINT64_MAX) noexcept {
	g_stream_store_epoch.fetch_add(1, std::memory_order_acq_rel);
}
[[nodiscard]] inline uint64_t StreamStoreEpoch() noexcept {
	return g_stream_store_epoch.load(std::memory_order_acquire);
}
// A queued draw runs with the packet epoch its record carries (ScopedPacketEpoch in the back
// thread's execute); elsewhere the live value is the current packet's.
inline thread_local bool     t_record_epoch_set = false;
inline thread_local uint64_t t_record_epoch     = 0;
[[nodiscard]] inline uint64_t StreamPacketEpoch() noexcept {
	return t_record_epoch_set ? t_record_epoch : g_stream_packet_epoch.load(std::memory_order_relaxed);
}
class ScopedPacketEpoch {
public:
	explicit ScopedPacketEpoch(uint64_t epoch) noexcept
	    : m_set(t_record_epoch_set), m_epoch(t_record_epoch) {
		t_record_epoch_set = true;
		t_record_epoch     = epoch;
	}
	~ScopedPacketEpoch() {
		t_record_epoch_set = m_set;
		t_record_epoch     = m_epoch;
	}
	ScopedPacketEpoch(const ScopedPacketEpoch&)            = delete;
	ScopedPacketEpoch& operator=(const ScopedPacketEpoch&) = delete;

private:
	bool     m_set;
	uint64_t m_epoch;
};

// KYTY_DISPATCH_CHAIN: 0 = a barrier pair around every direct dispatch (previous behavior);
// 1 = direct dispatches recorded back to back share one barrier pair while no guest sync point and
// no resource overlap separates them (dispatchChainPolicy.h; default); 2 = 1 plus verification:
// guest address overlaps between dispatches left without a barrier are counted as missed
// hazards, and "PERF dchain" reports the barrier counts.
[[nodiscard]] int DispatchChainMode();
namespace DispatchChain {
void Report(double seconds, uint64_t frames); // "PERF dchain" line in mode 2
} // namespace DispatchChain

// KYTY_UPLOAD_HEAD (uploadHeadPolicy.h): 0 = off, 1 (default) = on, 2 = on, with every upload checked
// against the recorded Vulkan calls before it moves (uploadHeadCheck.h).
[[nodiscard]] int         UploadHeadMode();
[[nodiscard]] inline bool UploadHeadEnabled() { return UploadHeadMode() != 0; }

class CommandBuffer {
public:
	~CommandBuffer() = default;

	KYTY_CLASS_NO_COPY(CommandBuffer);

	[[nodiscard]] bool IsInvalid() const noexcept { return m_buffer == nullptr; }

	void BeginRendering(const RenderState& state) const;
	void EndRendering() const;
	[[nodiscard]] bool Rendering() const noexcept { return m_rendering; }
	// Buffer writes of draws recorded in the open pass, made visible to later work when the pass
	// ends (EndRendering records the barrier). Nothing that runs outside a pass can be recorded
	// before that, so only draws see the writes late, and only draws of the same sync epoch.
	void DeferDrawWrites(vk::PipelineStageFlags stages, uint64_t sync_epoch) const noexcept {
		m_draw_write_stages |= stages;
		m_draw_write_epoch   = sync_epoch;
	}
	// The open pass holds buffer-writing draws of this sync epoch: a later buffer-writing draw of
	// the same epoch needs no hazard barrier (the first one of the pass ordered it after earlier work).
	[[nodiscard]] bool DrawWritesChained(uint64_t sync_epoch) const noexcept {
		return m_rendering && m_draw_write_stages && m_draw_write_epoch == sync_epoch;
	}
	// The open pass holds buffer writes of an earlier sync epoch, which the next draw may read.
	[[nodiscard]] bool DrawWritesStale(uint64_t sync_epoch) const noexcept {
		return m_draw_write_stages && m_draw_write_epoch != sync_epoch;
	}

	// Direct dispatches recorded back to back defer their trailing barrier (KYTY_DISPATCH_CHAIN).
	// Every Handle() use outside a DispatchRecording scope records it first, so anything else
	// recorded after a chain of dispatches is ordered after all of them, as without chaining.
	[[nodiscard]] DispatchChain::State& DispatchChainState() const noexcept { return m_dispatch_chain; }
	// Inside a DispatchRecording scope of a chain, recording into vk_buffer.
	[[nodiscard]] bool RecordsChainedDispatch(vk::CommandBuffer vk_buffer) const noexcept {
		return m_dispatch_recording && m_buffer == vk_buffer;
	}
	// The chained dispatch being recorded writes memory (DispatchChain::Decide gives it the chain's
	// hazard barrier if the chain has none yet).
	[[nodiscard]] bool ChainedDispatchWrites() const noexcept { return m_dispatch_writes; }
	void                                FlushDispatchChain() const;
	class DispatchRecording {
	public:
		DispatchRecording(const CommandBuffer& buffer, bool active, bool writes) noexcept
		    : m_buffer(buffer), m_active(active) {
			if (m_active) {
				m_buffer.m_dispatch_recording = true;
				m_buffer.m_dispatch_writes    = writes;
			}
		}
		~DispatchRecording() {
			if (m_active) {
				m_buffer.m_dispatch_recording = false;
				m_buffer.m_dispatch_writes    = false;
			}
		}
		DispatchRecording(const DispatchRecording&)            = delete;
		DispatchRecording& operator=(const DispatchRecording&) = delete;

	private:
		const CommandBuffer& m_buffer;
		bool                 m_active;
	};

	[[nodiscard]] vk::CommandBuffer Handle() const;
	// Buffer-cache upload batches: the trailing barrier of an upload is deferred. Every Handle()
	// use first records it, so nothing else is ever recorded between an upload and its barrier;
	// HandleForUpload() is for the next upload of the same batch only.
	[[nodiscard]] vk::CommandBuffer HandleForUpload() const;
	[[nodiscard]] bool UploadPostPending() const noexcept { return m_upload_post_pending; }
	void               DeferUploadPost() const noexcept { m_upload_post_pending = true; }
	void               FlushUploadPost() const;
	// KYTY_UPLOAD_BATCH=1: the copies of a batch are recorded with its barriers when it is flushed
	// (leading barrier, one vkCmdCopyBuffer per source and destination pair, trailing barrier).
	// The same rule as the trailing barrier applies: nothing else is recorded before the flush, so
	// the copies keep their place in the command stream. A region over bytes that a pending copy
	// writes flushes the pending ones first (write-after-write order).
	void DeferUploadCopies(vk::Buffer source, vk::Buffer destination,
	                       std::span<const vk::BufferCopy> regions) const;
	// KYTY_UPLOAD_HEAD: the cached-buffer ranges used so far, and the copies that run before the
	// whole command buffer (the scheduler records them at submission).
	[[nodiscard]] UploadHead::TouchLog& Touches() const noexcept { return m_touches; }
	void HoistUploadCopies(vk::Buffer source, vk::Buffer destination,
	                       std::span<const vk::BufferCopy> regions) const;
	[[nodiscard]] GraphicContext&   GetGraphics() const noexcept { return m_graphics; }
	[[nodiscard]] RenderContext&    GetContext() const noexcept { return m_context; }
	[[nodiscard]] HW::Context& GetRegisters() const noexcept {
		return t_register_override.registers != nullptr ? *t_register_override.registers : *m_registers;
	}
	[[nodiscard]] HW::UserConfig& GetUserConfig() const noexcept {
		return t_register_override.user_config != nullptr ? *t_register_override.user_config : *m_user_config;
	}
	[[nodiscard]] HW::Shader& GetShaders() const noexcept {
		return t_register_override.shaders != nullptr ? *t_register_override.shaders : *m_shaders;
	}

private:
	explicit CommandBuffer(CommandScheduler& scheduler);
	void Bind(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders) noexcept {
		m_registers   = &registers;
		m_user_config = &user_config;
		m_shaders     = &shaders;
	}

	void Begin();
	void End() const;

	RenderContext&      m_context;
	GraphicContext&     m_graphics;
	vk::CommandBuffer   m_buffer = nullptr;
	mutable RenderState m_render_state;
	mutable std::atomic_bool m_handle_used {false};
	mutable bool        m_rendering   = false;
	mutable bool        m_upload_post_pending = false;
	struct PendingUploadCopy {
		vk::Buffer     source;
		vk::Buffer     destination;
		vk::BufferCopy region;
	};
	mutable std::vector<PendingUploadCopy> m_upload_copies;
	mutable std::vector<vk::BufferCopy>    m_upload_regions; // flush scratch
	mutable std::vector<PendingUploadCopy> m_head_copies;    // HoistUploadCopies
	mutable UploadHead::TouchLog           m_touches;
	// The barrier before a batch of copies and the copies, then the barrier after them.
	static void RecordUploadCopies(vk::CommandBuffer buffer, std::vector<PendingUploadCopy>& copies,
	                               std::vector<vk::BufferCopy>& regions);
	static void RecordUploadPost(vk::CommandBuffer buffer);
	void        RecordHeadUploads(vk::CommandBuffer head);
	mutable vk::PipelineStageFlags m_draw_write_stages {};
	mutable uint64_t               m_draw_write_epoch = 0;
	mutable DispatchChain::State   m_dispatch_chain;
	mutable bool                   m_dispatch_recording = false;
	mutable bool                   m_dispatch_writes    = false;
	HW::Context*        m_registers   = nullptr;
	HW::UserConfig*     m_user_config = nullptr;
	HW::Shader*         m_shaders     = nullptr;

	friend class CommandScheduler;
};

namespace Pssr {
struct Request;
}

class RenderExecutor {
	struct GuestComputePairPreparation {
		const HW::ComputeShaderInfo& registers;
		std::array<uint32_t,3> groups;
		uint32_t mode;
		uint64_t label64, label32, writeback;
		std::shared_ptr<const ComputeCodeSnapshot> consumer_code;
		std::shared_ptr<const ComputeCpuSnapshot> consumer;
		LibKernel::Memory::DirectCpuStatus cpu_status=LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		LibKernel::Memory::DirectCpuStatus admission=LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		const char* site="compute.pair.no_consumer";
		uint64_t image_bytes=0;
		bool retain_output=false;
	};
	struct GuestIndirectComputePreparation {
		std::shared_ptr<const ComputeCpuSnapshot> cpu;
		GuestRange arguments;
		std::span<const uint8_t> bytes;
	};
public:
	explicit RenderExecutor(RenderContext& context): m_context(context) { DropTextureDescMemos(); }
	~RenderExecutor();
	KYTY_CLASS_NO_COPY(RenderExecutor);

	LibKernel::Memory::DirectCpuStatus DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, bool async_compute, const std::shared_ptr<const ComputeCodeSnapshot>& guest_code = {}, std::chrono::steady_clock::time_point prepare_deadline = {}, std::shared_ptr<const ComputeCpuSnapshot>* observed = nullptr, GuestComputePairPreparation* pair_preparation = nullptr, const std::shared_ptr<const ComputeCpuSnapshot>& resident_consumer = {},bool retain_consumer=false,GuestRange borrowed={},const std::shared_ptr<const ComputeCpuSnapshot>& borrowed_cpu={},bool keep_borrowed=false,bool overwrite_borrowed=false,const GuestIndirectComputePreparation* indirect_group=nullptr);
	LibKernel::Memory::DirectCpuStatus DispatchDirectImpl(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, bool async_compute, const std::shared_ptr<const ComputeCodeSnapshot>& guest_code, std::chrono::steady_clock::time_point prepare_deadline, std::shared_ptr<const ComputeCpuSnapshot>* observed, GuestComputePairPreparation* pair_preparation, const std::shared_ptr<const ComputeCpuSnapshot>& resident_consumer,bool retain_consumer,GuestRange borrowed,const std::shared_ptr<const ComputeCpuSnapshot>& borrowed_cpu,bool keep_borrowed,bool overwrite_borrowed,const GuestIndirectComputePreparation* indirect_group);
	void PublishResidentGuestComputePair(bool consumed=false,bool retain_consumer=false);
	[[nodiscard]] bool HasResidentGuestComputePair() const noexcept { return m_resident_compute_pair.has_value(); }
	// False only for thread-count arguments (KYTY_DISPATCH_THREADS_GPU) of a program that needs the
	// counts on the CPU: nothing was recorded, the caller dispatches directly.
	bool DispatchIndirect(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
	                      bool async_compute);
	void ProcessPssr(CommandBuffer& buffer, const Pssr::Request& request);

	void PrepareBindings(const ShaderStageRuntime& runtime, PreparedBindings& prepared);
	void                           FindBuffers(std::span<PreparedBindings* const> stages);
	void                           RebindBuffers(PreparedBindings& bindings);
	void                           RebindImages(PreparedBindings& bindings);
	void CommitBindings(CommandBuffer& buffer, vk::PipelineBindPoint pipeline_bind_point,
	                    const PipelineCache::Pipeline&     pipeline,
	                    std::span<PreparedBindings* const> bindings);
	[[nodiscard]] TextureBinding ResolveTexture(const ShaderRecompiler::IR::ImageResource&   resource,
	                                            const ShaderRecompiler::IR::DescriptorValue& value);
	// KYTY_RESOLVE_INPLACE (descriptors.cpp): a program resource's binding from the description memo.
	[[nodiscard]] bool ResolveKeptTexture(const ShaderRecompiler::IR::ImageResource&   resource,
	                                      const ShaderRecompiler::IR::DescriptorValue& value,
	                                      TextureBinding& out, bool verify,
	                                      PreparedBindings::ImageSlotMemo* slot, uint32_t memo_slot, bool replayed);
	// Every thread drops its texture description memo before its next lookup (descriptors.cpp).
	static void DropTextureDescMemos() noexcept;

private:
    void FinishGuestDrawResources();
    std::vector<LibKernel::Memory::DirectCpuLease>* m_guest_draw_resources=nullptr;
    // Set when the biased draw records its draw command; the finisher publishes nothing without it.
    bool m_guest_draw_emitted=false;
    // Depth lease of a draw that writes no depth; the finisher releases it without publication.
    uint64_t m_guest_depth_unwritten=0;
    uint64_t m_guest_stencil_unwritten=0;
    GuestRange m_guest_htile;
    uint64_t m_guest_htile_depth=0;
    uint32_t m_guest_htile_slice=0;
    bool m_guest_htile_clear=false;
    // This draw's read-only depth attachment, whose Z plane its shaders may sample through the attachment image under the target lease.
    // The GPU_READ right of that lease is queried at the first candidate descriptor (empty until then).
    ImageId m_guest_depth_sampled_image{};
    ImageInfo m_guest_depth_sampled_info{};
    std::optional<LibKernel::Memory::DirectCpuStatus> m_guest_depth_sampled_read;
    std::array<LibKernel::Memory::DirectGpuDrawAttachment,3> m_guest_htile_attachments{};
    std::array<std::vector<uint8_t>,2> m_guest_depth_bytes;
    std::vector<uint32_t> m_guest_htile_words;
 // dcc_keys: the metadata of a written DCC image, published as 0xff (uncompressed) after its data.
 struct GuestComputeWrite {
  uint64_t address=0,size=0;
  bool image=false,dcc_keys=false;
  bool operator==(const GuestComputeWrite&) const = default;
 };
 struct GuestIndirectComputeResources {
  std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> owner;
  std::vector<GuestComputeWrite> writes;
  std::array<GuestRange,2> images;
  std::array<ImageId,2> ids{};
  std::array<vk::Image,2> handles{};
  unsigned dispatched=0;
 };
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestIndirectComputeResources(const GuestIndirectComputePreparation& group,GuestIndirectComputeResources& resources);
 [[nodiscard]] bool GuestIndirectComputeImagesCurrent(GuestIndirectComputeResources& resources,const PreparedBindings& bindings);
    [[nodiscard]] bool KeepDrawScopeForReadback(const DrawRenderState& state,std::span<const GuestComputeWrite> writes) const;
 // Each written range has one physical view (SingleCpuGpuView).
 [[nodiscard]] bool NativeOutputViewsUnique(const ComputeCpuSnapshot& cpu);
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestComputeResources(const ComputeCpuSnapshot& cpu,std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch>& owner,std::vector<GuestComputeWrite>& writes,GuestRange borrowed={},bool overwrite_borrowed=false);
 struct GuestResourceStage { const ShaderRecompiler::IR::ShaderInfo* info=nullptr; const ShaderRecompiler::IR::ResourceSnapshot* resources=nullptr; bool pixel_gds_append=false; bool pixel=false; };
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestResourceBatch(std::span<const GuestResourceStage> stages,std::span<const GuestRange> fixed_reads,std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch>& owner,std::vector<GuestComputeWrite>& writes,bool retry_texture_lock=false,bool has_index=false,GuestRange borrowed={},bool overwrite_borrowed=false,std::span<const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>> retained_writers={});
 struct GuestComputePairResources {
  std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> owner;
  std::array<LibKernel::Memory::DirectCpuLease,2> labels;
  LibKernel::Memory::DirectCpuLease label64_write;
  GuestComputeWrite image;
  std::optional<GuestComputeWrite> consumer_write;
  std::array<GuestComputeWrite,2> dcc_keys{};
  ImageInfo consumer_image;
  ImageId producer_image{};
  vk::Image producer_handle{};
  bool publish_before_label=false;
  bool producer_published=false;
  std::optional<uint64_t> deferred_label;
 };
 std::optional<GuestComputePairResources> m_resident_compute_pair;
 [[nodiscard]] bool ResidentGuestComputeImageCurrent(GuestComputePairResources& pair,bool retain_handle=false);
 [[nodiscard]] bool ResidentGuestComputeKeysCurrent(const GuestComputePairResources& pair);
 [[nodiscard]] bool DeferResidentGuestComputeLabel(uint64_t value);
 void PublishResidentGuestComputeProducer();
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestComputePairResources(const ComputeCpuSnapshot& producer,const ComputeCpuSnapshot& consumer,uint64_t label64,uint64_t label32,uint64_t writeback,GuestComputePairResources& out);
 // Biased draws: one batch over the shader resources, vertex fetch and indices, opened after the targets.
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus BeginGuestDrawResources(uint64_t submit_id, const DrawRenderState& state,std::vector<GuestComputeWrite>& writes,GuestRange index={});
 // Biased-domain prelude shared by DrawAuto and DrawIndex; exactly one of the two args is set.
 bool GuestDraw(uint64_t submit_id,CommandBuffer& buffer,const DrawIndexArgs* index_args,const DrawAutoArgs* auto_args,std::shared_ptr<GpuCodeSelection>* selection);
 // Its body.
 bool GuestDrawRoute(uint64_t submit_id,CommandBuffer& buffer,const DrawIndexArgs* index_args,const DrawAutoArgs* auto_args,std::shared_ptr<GpuCodeSelection>* selection);
 void PublishGuestComputeResources(LibKernel::Memory::DirectGpuResourceBatch& owner,std::span<const GuestComputeWrite> writes,bool dispatch=false,bool allow_mirror=true,const GuestComputePairResources* deferred_release=nullptr,GuestRange borrowed={},ImageId mip_image={},uint32_t mip_level=0);
    std::array<GuestCmaskClear,RENDER_COLOR_ATTACHMENTS_MAX>* m_guest_clears=nullptr;

	// False, with nothing drawn, when the draw's indirect records need CPU counts.
	// submit_id: the PM4 submission whose preparation deadline a biased draw shares.
	bool DrawIndex(uint64_t submit_id, CommandBuffer& buffer, const DrawIndexArgs& args, std::shared_ptr<GpuCodeSelection>* selection = nullptr);
	bool DrawAuto(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args, std::shared_ptr<GpuCodeSelection>* selection = nullptr);
	// Callers outside a PM4 submission: no submit id, as before the biased route existed.
	bool DrawIndex(CommandBuffer& buffer, const DrawIndexArgs& args) { return DrawIndex(0, buffer, args); }
	bool DrawAuto(CommandBuffer& buffer, const DrawAutoArgs& args) { return DrawAuto(0, buffer, args); }

	// KYTY_CP_PIPELINE (cpPipeline.h). How much of PrepareDrawRenderState already ran: nothing, the
	// program lookup, or the lookup after the image heap's BeginDraw.
	enum class DrawPrepared { No, LookedUp, LookedUpHeapBegun };
	bool DrawIndexBody(uint64_t submit_id, CommandBuffer& buffer, const DrawIndexArgs& args,
	                   DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage);
	bool DrawAutoBody(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args,
	                  DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage);
	bool DrawIndexBodyImpl(uint64_t submit_id, CommandBuffer& buffer, const DrawIndexArgs& args,
	                       DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage);
	bool DrawAutoBodyImpl(uint64_t submit_id, CommandBuffer& buffer, const DrawAutoArgs& args,
	                      DrawRenderState* prepared, CpPipeline::DrawRecord* record, DrawPrepared stage);
	// GPU thread: looks the draw's programs up and queues it; false when it must run here.
	bool PipelineDraw(CommandBuffer& buffer, const DrawIndexArgs* index_args,
	                  const DrawAutoArgs* auto_args);
	static void PipelineExecute(void* context, CpPipeline::DrawRecord& record);
	static void PipelineRelookup(void* context, CpPipeline::DrawRecord& record);
	static void PipelineFeedback(void* context, const CpPipeline::DrawRecord& record);
	static void PipelineHeap(void* context);
	// KYTY_PIPELINE_PARALLEL (pipelineCache.h): predicts the pipelines of the queued draws.
	static void PipelinePrefetch(void* context);

	struct GraphicsBindings {
		std::array<PreparedBindings, 3> vertex;
		PreparedBindings                pixel;
	};

	void PrepareGraphicsBindings(std::span<PreparedBindings* const> stages,
	                             std::span<RenderColorInfo> colors);
	// Only prepare_only can yield; callers discard all prepared leases before suspending PM4.
	bool ResolveRenderColorTarget(CommandBuffer& buffer, RenderColorInfo& target,
	                              uint32_t render_target_slot, bool ignore_target_mask = false,
	                              bool exact_format = false,
	                              TextureCache::FindImageMemo* memo = nullptr, bool prepare_only = false);
	// memo (KYTY_TARGET_REUSE, KYTY_BIND_PROF): pass an empty one; FindImage fills it when its search may be kept.
	// False, with nothing acquired, when a biased-domain prepare must retry the draw.
	bool ResolveRenderDepthTarget(CommandBuffer& buffer, RenderDepthInfo& target,
	                              TextureCache::FindImageMemo* memo = nullptr, bool prepare_only = false);
	[[nodiscard]] bool DepthStencilCopy(CommandBuffer& buffer);
	[[nodiscard]] bool CopyDepthToColor(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                   const DrawEmitInfo& emit, DrawRenderState& state);
	[[nodiscard]] bool PrepareDrawRenderState(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                          DrawRenderState& state,
	                                          CpPipeline::DrawRecord* record = nullptr,
	                                          DrawPrepared prepared = DrawPrepared::No);
	void ExecutePreparedDraw(CommandBuffer& buffer, const DrawCallInfo& draw,
	                         DrawRenderState& state, const DrawEmitInfo& emit,
	                         const DrawIndexBufferSource& index_source, std::span<const GuestComputeWrite> guest_writes);
	// KYTY_ASYNC_PIPELINE: true when each target of the draw was drawn in an earlier guest frame;
	// notes the targets of a draw that is drawn (not skipped).
	[[nodiscard]] bool AsyncTargetsDrawnBefore(const DrawRenderState& state, uint64_t frame);
	// KYTY_ASYNC_GEOMETRY_PASS: true when the draw adds a new target to a 3D pass that already runs.
	[[nodiscard]] bool AsyncGeometryPass(const DrawRenderState& state, uint64_t frame);
	// Why a draw waits for its missing pipeline instead of being skipped (an AsyncBlock* counter); Count: it may
	// be skipped. `passes`: drawn in aliased-target passes.
	[[nodiscard]] PerfStats::Counter AsyncBlockReason(const DrawRenderState& state, bool passes);
	// True when a draw into one of them was skipped lately (KYTY_ASYNC_CLEAR_STALE).
	bool               NoteAsyncTargetsDrawn(const DrawRenderState& state, uint64_t frame);
	void               NoteAsyncTargetsSkipped(const DrawRenderState& state, uint64_t frame);
	void               LogAsyncTargets(char kind, const DrawRenderState& state, uint64_t frame);
	[[nodiscard]] RenderState AcquireRenderTargets(CommandBuffer& buffer, RenderColorInfo* colors,
	                                               uint32_t color_count, RenderDepthInfo& depth,
	                                               vk::ImageAspectFlags& feedback_aspects,
	                                               std::span<PreparedBindings* const> stages = {});
	[[nodiscard]] bool        ResolveColorTargets(CommandBuffer& buffer);
	[[nodiscard]] bool        ConsumeMetadataColorOperation(CommandBuffer& buffer);
	void                      BindImage(ImageId id, bool storage);
	void                      BindRenderTarget(ImageId id);
	void                      ResetBindings();
	[[nodiscard]] bool        TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
	                                                     const CommandBuffer&          buffer);
	[[nodiscard]] bool TryConsumeComputeFill(const ShaderComputeInputInfo& input,
	                                        CommandBuffer& command, uint32_t group_x,
	                                        uint32_t group_y, uint32_t group_z, uint32_t mode);
	void                      CreatePssrPipelines();
	void                      CreateDispatchThreadsPipeline();
	void RecordDispatchGroups(vk::CommandBuffer vk_buffer, const ShaderComputeInputInfo& input,
	                          const PreparedBindings& bindings, vk::DescriptorBufferInfo threads,
	                          vk::DescriptorBufferInfo groups);
	// Writes the request's motion vectors with their offset applied to m_pssr_motion and points
	// motion at it; false when the image can't be made.
	[[nodiscard]] bool        FixMotion(vk::CommandBuffer command, const Pssr::Request& request,
	                                    Dlss::Resource& motion);
	[[nodiscard]] bool        Upscale(vk::CommandBuffer command, const Pssr::Request& request,
	                                  Dlss::Inputs& inputs);

	// A null feature is one the upscaler refused or failed.
	struct UpscalerContext {
		uint64_t                           context;
		Dlss::Creation                     creation;
		std::unique_ptr<Upscaler::Feature> feature;
	};

	// GET_LOD_STATS counters since their last reset. With --lod-stats a bound T# with counting
	// enabled counts as sampled at its BASE_LEVEL, clamped when its MIN_LOD lies above that level.
	struct MipStatsCounter {
		uint8_t finest_level = 15; // no samples
		bool    clamped      = false;
		bool    unclamped    = false;
	};

	void NoteLodStats(const ShaderTextureResource& descriptor);

	RenderContext&                        m_context;
	// KYTY_ASYNC_PIPELINE: per guest target subresource (address, level, layer, format), its real draws;
	// with KYTY_COMPILE_LOG, the guest frame of its last skipped draw not yet followed by a drawn one.
	std::unordered_map<uint64_t, AsyncTargetHistory> m_async_targets;
	std::unordered_map<uint64_t, uint64_t>           m_async_skipped_targets;
	bool                                  m_lod_stats = Config::LodStatsEnabled();
	GraphicsBindings                     m_graphics_bindings;
	PreparedBindings                     m_compute_bindings;
	std::unique_ptr<Buffer>               m_guest_compute_snapshots;
	DispatchChain::Accesses              m_chain_accesses;
	std::vector<DispatchChain::Access>   m_chain_guest_accesses;
	std::vector<ImageId>                  m_bound_images;
	std::vector<vk::DescriptorImageInfo>  m_descriptor_images;
	std::vector<vk::WriteDescriptorSet>   m_descriptor_writes;
	vk::DescriptorSetLayout               m_pssr_descriptor_layout = nullptr;
	vk::PipelineLayout                    m_pssr_pipeline_layout   = nullptr;
	vk::Pipeline                          m_pssr_pipeline          = nullptr;
	vk::Pipeline                          m_pssr_motion_pipeline   = nullptr;
	VulkanImage*                          m_pssr_motion            = nullptr; // owned
	vk::ImageView                         m_pssr_motion_view       = nullptr;
	vk::DescriptorSetLayout               m_threads_descriptor_layout = nullptr;
	vk::PipelineLayout                    m_threads_pipeline_layout   = nullptr;
	vk::Pipeline                          m_threads_pipeline          = nullptr;
	vk::QueryPool                         m_pssr_queries           = nullptr; // KYTY_PSSR_PROF
	uint32_t                              m_pssr_query             = 0;
	std::vector<UpscalerContext>          m_upscaler_contexts;
	std::array<MipStatsCounter, 256>      m_mip_stats {};
	std::unique_ptr<Buffer>               m_guest_compute_readback;

	friend class CommandProcessor;
#if defined(KYTY_FEX_TEST_HOOKS)
	friend void ::GuestFixtures::WatchLoadTextureRendererContracts();
#endif
	friend struct RenderExecutorTestAccess;
};

[[nodiscard]] bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                                            uint32_t group_y, uint32_t group_z, uint32_t mode,
                                            ShaderBufferResource& descriptor,
                                            uint32_t& packed_clear, uint64_t& size);

} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_ */
