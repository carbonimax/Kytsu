#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/pipeline/asyncPipelinePolicy.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/rectListShader.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderCompiler.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

struct AliasedColorTargets;
struct GraphicContext;
class CommandBuffer;
class ShaderStore;

namespace ShaderRecompiler::IR {
class ImageHeapSource;
} // namespace ShaderRecompiler::IR

namespace HW {
class Context;
class UserConfig;
} // namespace HW

#pragma pack(push, 1)

struct PipelineStaticParameters {
	bool                       negative_one_to_one      = false;
	bool                       depth_clip_enable        = true;
	vk::PrimitiveTopology      topology                 = vk::PrimitiveTopology::ePointList;
	// 0 without tessellation, 3 for a rectangle list, else the input control points.
	uint8_t                    patch_control_points     = 0;
	bool                       primitive_restart_enable = false;
	uint32_t                   samples                  = 1;
	bool                       sample_shading_enable    = false;
	bool                       alpha_to_coverage_enable = false;
	uint32_t                   color_mask[RENDER_COLOR_ATTACHMENTS_MAX]           = {};
	bool                       provoking_vtx_last                                 = false;
	vk::PolygonMode            polygon_mode                                       = vk::PolygonMode::eFill;
	uint8_t                    color_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	uint8_t                    alpha_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	bool                       separate_alpha_blend[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	bool                       blend_enable[RENDER_COLOR_ATTACHMENTS_MAX]         = {};
	// Layers of the bound targets when the shader selects one, else 0.
	uint16_t                   layer_limit                                        = 0;
	// HW::Context::GetExcludedSamples: the fragment shader leaves these samples uncovered.
	uint32_t                   excluded_samples[2]                                = {};

	bool operator==(const PipelineStaticParameters& other) const noexcept;
};

#pragma pack(pop)

static_assert(std::is_trivially_copyable_v<PipelineStaticParameters>);
static_assert(std::is_standard_layout_v<PipelineStaticParameters>);
static_assert(alignof(PipelineStaticParameters) == 1);
static_assert(sizeof(PipelineStaticParameters) == 125);

struct PipelineRenderingState {
	std::array<vk::Format, RENDER_COLOR_ATTACHMENTS_MAX> color_formats {};
	vk::Format                                           depth_format   = vk::Format::eUndefined;
	vk::Format                                           stencil_format = vk::Format::eUndefined;
	uint32_t                                             color_count    = 0;
	// The draw samples the depth target it writes and the host has no dynamic loop state.
	bool                                                 depth_feedback = false;

	bool operator==(const PipelineRenderingState&) const = default;
};

struct PipelineVertexInputState {
	struct Binding {
		uint32_t stride                           = 0;
		bool     instance                         = false;
		bool     operator==(const Binding&) const = default;
	};
	struct Attribute {
		uint32_t offset                             = 0;
		uint8_t  binding                            = 0;
		bool     operator==(const Attribute&) const = default;
	};

	std::array<Binding, ShaderVertexInputInfo::RES_MAX>   bindings {};
	std::array<Attribute, ShaderVertexInputInfo::RES_MAX> attributes {};
	uint8_t                                               binding_count   = 0;
	uint8_t                                               attribute_count = 0;

	bool operator==(const PipelineVertexInputState&) const = default;
};

struct ShaderProgram {
	uint64_t         id     = 0;
	vk::ShaderModule module = nullptr;

	// A module loaded from the shader store has no handle module until a pipeline needs it.
	explicit operator bool() const { return id != 0; }
};

// A compiled program variant. The handle id is stable across runs: it hashes the program key,
// push data start, specialization and function code, which with the host and the build decide
// the SPIR-V. A pipeline is built from its key and its stages' modules alone.
struct ShaderModule {
	ShaderProgram                                handle;
	ShaderRecompiler::IR::CompiledShaderInfo     program;
	ShaderRecompiler::IR::ResourceSpecialization specialization;
	std::vector<uint32_t>                        function_code;
	// VS or LS: the host format of each vertex input attribute.
	std::vector<vk::Format>                      vertex_formats;
	// Rectangle-list PS: the parameters it reads.
	std::vector<RectListParameter>               rect_parameters;
	// Indirect mesh draw: a task shader reads the records and launches the groups.
	bool                                         mesh_task = false;
	// Loaded from the shader store: 1 + the index of its SPIR-V there (ShaderStore::ReadSpirv),
	// from which the handle module is created when a pipeline needs it; 0 otherwise.
	uint32_t                                     store_spirv = 0;
	// Loaded from the shader store and not used yet in this launch.
	bool                                         store_use_pending = false;
	// Loaded with KYTY_SHADER_STORE=2: its first use retranslates it to check the store.
	bool                                         store_verify_pending = false;
};

// A draw's topology, shader stages (from PipelineCache::GetGraphicsPrograms) and targets.
struct DrawRenderState {
	const GraphicsCodeSnapshots* guest_code = nullptr;
	RenderDepthInfo                      depth_info;
	RenderColorInfo                      color_info[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	uint32_t                             color_count                              = 0;
	// Slots drawn in one pass each (aliased targets that cannot share one attachment).
	uint32_t                             aliased_passes                           = 0;
	// Color targets the pixel program writes.
	uint32_t                             mrt_mask                                 = 0;
	vk::PrimitiveTopology                topology = vk::PrimitiveTopology::ePointList;
	bool                                 primitive_restart_enable                 = false;
	bool                                 ps_active                                = false;
	std::array<ShaderVertexInputInfo, 3> vertex_info;
	ShaderPixelInputInfo                 ps_input_info;
	// Input: an indirect draw whose records the GPU reads, with the user-data slots it patches.
	// A mesh draw then reads them from a task shader when the payload fits
	// (vertex_info[0].indirect_draw).
	ShaderIndirectOffsets                indirect_offsets;
	uint32_t                             indirect_count = 0;
	// Output (KYTY_TESS_PRETRANSLATE): skipped while workers translate its tessellation stages.
	bool                                 tess_deferred  = false;

	[[nodiscard]] std::span<const ShaderVertexInputInfo> VertexStages() const {
		return {vertex_info.data(), vertex_info[1].stage ? 3u : 1u};
	}
};

// KYTY_DRAW_STATE_IN_PLACE (after zinc-builds/KytyPS5 #25, GPL-2.0): how a queued draw's state starts
// before its program lookup. 0 = value-initialized, the old path. 1 (default) = only the parts that the
// lookup and the target resolution do not rebuild are reset (depth, first color entry, counts, stage
// handles), and a prepared draw skips its unused local state. 2 = 1 on a state filled with 0xa5 first,
// with a second lookup on a value-initialized state compared to it ("KYTY_DRAW_STATE_IN_PLACE=2" lines).
// Mode 1 can switch between frames (KYTY_AB_FLAG=draw_state_in_place: arm 0 runs mode 0, arm 1 mode 1;
// with =0 or =2 both arms run that mode).
[[nodiscard]] int DrawStateInPlaceMode() noexcept;
void              ResetDrawStateForLookup(DrawRenderState& state, vk::PrimitiveTopology topology, int mode);
// The first field built by the lookup where `state` and `reference` differ, or nullptr. A draw without a
// vertex program in both compares only that. `offset`: the first differing byte (padding left out),
// from the start of the state.
[[nodiscard]] const char* DrawStateLookupDiff(const DrawRenderState& state,
                                              const DrawRenderState& reference, size_t& offset);

// Common::DbgReportContext writer for a ShaderRecompiler::FatalShader: a fatal stop while a shader is
// translated, specialized or compiled writes its decoded listing to <shader log folder>/fatal/, next
// to the other shader dumps; the console and log get its stage, hash and file name (or the whole
// listing if the file cannot be created).
void WriteFatalShader(const void* context);

struct PipelineCacheFeedback {
	bool valid = false;
	bool hit   = false;
};

// Thrown by a biased draw's program lookup when its CPU read set may not read the SRT (no CPU_READ):
// the draw catches it outside the render context lock, replays the walk under GPU authority into
// the frozen copy and retries. The plan stays owned by the cache, which nothing changes in between.
struct GuestSrtReplay {
	const ShaderRecompiler::IR::ResourcePlan* plan = nullptr;
	std::vector<uint32_t>                     user_data;
	uint64_t                                  shader_base = 0;
	ShaderRecompiler::IR::ImageHeapSource*    image_heap  = nullptr;
	bool                                      null_descriptor_supported = true;
	bool                                      emulate_image_min_lod     = false;
	uint64_t                                  hash    = 0;
	uint64_t                                  address = 0;
	uint32_t                                  dwords  = 0;
	uint32_t                                  status  = 0;
	uint64_t                                  eud_address = 0;
	uint32_t                                  eud_bytes = 0;
	uint32_t                                  eud_sgpr = UINT32_MAX;
	uint64_t                                  eud_pointer_address = 0;
};
// Returns false on a PM4 retry before the deadline. Other failures stop the draw.
[[nodiscard]] bool ReplayGuestSrt(const GuestSrtReplay& replay,std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary);
// Biased compute preparation: the refusal site of a plan it cannot materialize, else nullptr. Instruction and
// descriptor counts are not limited here: the walker, the read set budgets and the resource batch bound them.
// `dma_probe` admits read-only DMA plans (see GuestDmaProbe).
[[nodiscard]] const char* GuestComputePlanRefusal(const ShaderRecompiler::IR::ResourcePlan& plan, bool dma_probe = false, bool projected_consumer = false, bool keep_bvh_probe = false) noexcept;
// DMA source of a plan, in refusal order: "bvh", "indirect" or "address".
[[nodiscard]] const char* GuestDmaKind(const ShaderRecompiler::IR::ResourcePlan& plan) noexcept;

// The owning renderer serializes access, including saves while the GPU is running.
class PipelineCache {
	friend struct PipelineCacheTestAccess;

public:
	PipelineCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap);
	~PipelineCache();
	KYTY_CLASS_NO_COPY(PipelineCache);
	// Waits for the pipeline workers, stops the driver cache writer, then writes the driver cache if
	// it changed.
	void Save();

	struct Pipeline {
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		// The push constant range's stages, which every update names.
		vk::ShaderStageFlags    push_stages;
		bool                    uses_push_descriptors = false;
		bool                    uses_image_heap       = false;
		// Prewarmed from the shader store and not used yet in this launch: its record id.
		uint64_t                store_id              = 0;
	};

	// Reads the shaders and registers bound in `command` into the state's shader stages.
	// `single_sample` selects the pixel permutation; `aliased` merges aliased color targets.
	// `may_defer_tess`: a first lookup whose caller skips a draw left without a vertex program
	// (KYTY_TESS_PRETRANSLATE, state.tess_deferred).
	void GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state,
	                         bool single_sample = false, const AliasedColorTargets* aliased = nullptr,
	                         bool may_defer_tess = false);
	// An empty program skips the dispatch. `shader_data_buffer`: the program's shader data goes to
	// its buffer, never to push constants (the GPU writes the thread counts there).
	ShaderProgram GetComputeProgram(const HW::ComputeShaderInfo& regs,
	                                ShaderComputeInputInfo&      input_info,
	                                bool                         shader_data_buffer = false);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestComputeCpu(const HW::ComputeShaderInfo& regs,uint32_t mode,uint32_t x,uint32_t y,uint32_t z,bool async_compute,const std::shared_ptr<const ComputeCodeSnapshot>& code,std::chrono::steady_clock::time_point deadline,std::shared_ptr<const ComputeCpuSnapshot>& out,bool projected_consumer=false,bool indirect_group=false);
 ShaderProgram GetPreparedComputeProgram(const HW::ComputeShaderInfo& regs,ShaderComputeInputInfo& input,const ComputeCpuSnapshot& snapshot);

	Pipeline& GetGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state) {
		return GetGraphicsPipeline(command, state, {state.color_info, state.color_count});
	}
	// `colors`: the attachments of one pass (all of the state's, or one aliased-target pass).
	Pipeline& GetGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                              std::span<const RenderColorInfo> colors,
	                              bool                             depth_feedback = false);
	Pipeline& GetComputePipeline(const ShaderComputeInputInfo& input_info);
	// KYTY_ASYNC_PIPELINE (default on, =0 off; needs the KYTY_PIPELINE_PARALLEL workers): a
	// draw whose pipeline is missing may be skipped while the workers create it (SkipMissing), for
	// ASYNC_PIPELINE_SKIP_FRAMES guest frames at most; then it waits like any miss.
	[[nodiscard]] bool AsyncEnabled() const { return m_async; }
	// KYTY_ASYNC_TESS (default on with async pipelines, =0 off): tessellation draws skipped until
	// created, no cap, depth-only ones too.
	[[nodiscard]] bool AsyncTess() const { return m_async_tess; }
	// The created pipeline, or nullptr (missing: SkipMissing or GetGraphicsPipeline).
	Pipeline* FindGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                               std::span<const RenderColorInfo> colors, bool depth_feedback);
	// A missing pipeline: hands it to the workers (ahead of the predicted ones, in first-skip order;
	// a predicted key moves there at its first skip) and returns true while the draw
	// may still be skipped; false once it is created, or once its skip cap is reached while it is
	// still queued (the draw waits and creates it; one key per guest frame, KYTY_PIPELINE_BLOCKING_FIRST=0: all).
	// KYTY_PIPELINE_PROBE_THREADS=N (default 1..4, macOS 0 = off): N threads first ask the driver to create it from its cache only, so that a cached pipeline does not
	// wait behind the workers' compiles.
	[[nodiscard]] bool SkipMissing(const CommandBuffer& command, const DrawRenderState& state,
	                               std::span<const RenderColorInfo> colors, bool depth_feedback);
	// Guest frames so far (the skip cap's clock).
	void NextFrame() { m_frame.fetch_add(1, std::memory_order_relaxed); }
	[[nodiscard]] uint64_t Frame() const { return m_frame.load(std::memory_order_relaxed); }

	// KYTY_PIPELINE_PARALLEL=N (default half the hardware threads, 1..8; 0 = off): N worker threads
	// create the graphics pipelines of draws queued behind a missing one (KYTY_CP_PIPELINE back
	// thread). At a miss, and while it waits for a pipeline a worker is creating, the back calls the
	// hook, which predicts the keys of the queued draws and calls Prefetch. A draw still waits for its
	// own pipeline; a wrong prediction only costs a compilation (the lookup stays the only source of
	// truth).
	using PrefetchHook = void (*)(void* context);
	void SetPrefetchHook(PrefetchHook hook, void* context) {
		m_prefetch_hook    = hook;
		m_prefetch_context = context;
	}
	[[nodiscard]] bool ParallelEnabled() const { return m_pool != nullptr; }
	// Starts creating the pipeline of a queued draw (predicted targets) if it is missing.
	// `blocking`: the draw may not be skipped, so its key goes ahead of every other job
	// (KYTY_PIPELINE_BLOCKING_FIRST, default on, "0": behind the skipped ones, as the other predictions).
	// `record`: the CP record index, for the compile log (F line).
	void Prefetch(const HW::Context& ctx, const HW::UserConfig& ucfg, const DrawRenderState& state,
	              std::span<const RenderColorInfo> colors, bool blocking, uint64_t record = 0);

private:
	struct ProgramCache;
	struct PendingPipeline;
	struct ParallelPool;

	struct GraphicsPipelineKey {
		PipelineRenderingState   rendering;
		std::array<uint64_t, 3>  vertex_shader_ids {};
		uint64_t                 ps_shader_id = 0;
		PipelineVertexInputState vertex_input;
		PipelineStaticParameters static_params;

		bool operator==(const GraphicsPipelineKey& other) const {
			return rendering == other.rendering && vertex_shader_ids == other.vertex_shader_ids &&
			       ps_shader_id == other.ps_shader_id && vertex_input == other.vertex_input &&
			       static_params == other.static_params;
		}
	};

	struct PipelineKeyHash {
		static void Mix(std::size_t& hash, std::size_t value) {
			hash ^= value + static_cast<std::size_t>(0x9e3779b97f4a7c15ull) + (hash << 6u) +
			        (hash >> 2u);
		}
	};

	struct GraphicsPipelineKeyHash {
		std::size_t operator()(const GraphicsPipelineKey& key) const;
	};

	// The key of a draw's pipeline. `predict`: a queued draw with predicted targets; false wherever
	// the real lookup would stop the emulator.
	[[nodiscard]] bool MakeGraphicsKey(const HW::Context& ctx, const HW::UserConfig& ucfg,
	                                   const DrawRenderState&           state,
	                                   std::span<const RenderColorInfo> colors, bool depth_feedback,
	                                   bool predict, GraphicsPipelineKey& key) const;

	// Compile log (K and F lines): vs0 vs1 vs2 ps | color_count formats depth stencil feedback | bindings
	// (stride:instance) / attributes (offset:binding) | static parameters (packed bytes) | key hash.
	[[nodiscard]] static std::string KeyText(const GraphicsPipelineKey& key);

	GraphicContext&               m_graphics;
	std::unique_ptr<ProgramCache> m_program_cache;
	// Guest GPU thread only, with fresh SRT observations on each use.
	struct GuestComputePlanEntry {
		std::vector<uint32_t> key;
		std::shared_ptr<ComputeCpuSnapshot> snapshot;
	};
	std::array<GuestComputePlanEntry,128> m_guest_compute_plans;
	size_t m_next_guest_compute_plan=0;
	// The shader store (KYTY_SHADER_STORE, --shader-cache), loaded by m_warm_up. Every other member
	// function waits for the warm-up first.
	std::unique_ptr<ShaderStore>  m_store;
	std::thread                   m_warm_up;
	// Loaded modules whose handle module a new pipeline needed (the thread creating pipelines: the
	// GPU thread, or the KYTY_CP_PIPELINE back thread while the GPU thread only looks up programs).
	uint64_t                      m_stored_modules_created = 0;
	vk::PipelineCache             m_driver_cache = nullptr;
	std::filesystem::path         m_driver_cache_path;
	std::chrono::steady_clock::time_point m_next_driver_cache_save;
	bool                          m_driver_cache_dirty = false;
	uint64_t                      m_saved_payload_hash = 0; // payload of the file on disk, writer only
	// 1b7ea368: the periodic driver cache write (~40 ms for 20 MB) runs here, not on the thread that
	// creates pipelines. Save() stops it.
	std::mutex                    m_cache_write_mutex;
	std::condition_variable_any   m_cache_write_ready;
	bool                          m_cache_write_queued = false;
	std::jthread                  m_cache_writer;
	std::unordered_map<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_graphics_pipelines;
	std::unordered_map<uint64_t, Pipeline>                                     m_compute_pipelines;
	std::unordered_map<uint64_t, Pipeline> m_compute_base_pipelines; // for dispatches with a start
	// KYTY_PIPELINE_PARALLEL: pipelines handed to the workers and not looked up yet (the thread that
	// creates pipelines owns the map; the workers only fill the entries).
	std::unordered_map<GraphicsPipelineKey, std::shared_ptr<PendingPipeline>, GraphicsPipelineKeyHash>
	                              m_pending;
	std::unique_ptr<ParallelPool> m_pool;
	bool                          m_async = false;
	bool                          m_blocking_first = false; // KYTY_PIPELINE_BLOCKING_FIRST (Prefetch, SkipMissing)
	uint64_t                      m_cap_wait_frame = ASYNC_PIPELINE_NOT_SKIPPED; // AsyncPipelineWaitAtCap
	bool                          m_async_tess = false; // KYTY_ASYNC_TESS (default on, =0 off): no skip cap for tessellation
	bool                          m_shown_first = false; // KYTY_ASYNC_SHOWN_FIRST (default on, =0 off): AsyncPipelineTurn
	// KYTY_PS_EMIT_ASYNC (default on, "0" turns it off; needs async pipelines and pixel pretranslation): new pre-translated
	// pixel permutations are emitted by pretranslation workers while their draws are skipped.
	bool                          m_ps_emit_async = false;
	// KYTY_PIPELINE_WAIT_SCAN (default on with async pipelines, "0" off): a pipeline the CP back thread
	// must wait for is created by a worker while the back thread keeps handing the queued draws'
	// pipelines to the other workers.
	bool                          m_wait_scan = false;
	// KYTY_PS_EMIT_ASYNC: the frames each target was drawn in, by registers (program lookup thread).
	std::unordered_map<uint64_t, AsyncTargetHistory> m_ps_targets;
	// KYTY_DRAW_LOOKUP_MEMO (program lookup thread): the notes of m_ps_targets already made, and the export
	// mapping of each color format (layout, type, order), 0x100 | packed once known.
	AsyncTargetNotes              m_ps_target_notes;
	std::array<uint16_t, 64 * 8 * 4> m_export_mappings {};
	// `depth_only`: a draw without color targets passes on its depth target alone (KYTY_TESS_PRETRANSLATE, as
	// KYTY_ASYNC_TESS skips depth-only tessellation draws).
	[[nodiscard]] bool PsTargetsDrawnBefore(const HW::Context& context, uint32_t colors, bool depth_only = false) const;
	std::atomic<uint64_t>         m_frame {0};
	PrefetchHook                  m_prefetch_hook    = nullptr;
	void*                         m_prefetch_context = nullptr;
	// LoadStoredModule runs on the workers too.
	std::mutex                    m_module_mutex;

	void InitializeDriverCache();
	// Marks the driver cache changed and, once per interval, has the writer thread write it.
	void CheckpointDriverCache(PipelineCacheFeedback feedback);
	// The writer thread, or Save() once the writer has stopped.
	void WriteDriverCache();
	// Worker or the thread that needs it: creates a pending pipeline.
	// `cached_only`: false without a pipeline when the driver would have to compile it.
	bool CreatePending(PendingPipeline& job, bool worker, bool cached_only = false);
	// A probe thread (KYTY_PIPELINE_PROBE_THREADS).
	void ProbeSkipped();
	// Hands a missing key to the workers (`first`: a skip miss, `blocking`: predicted for a draw that will wait,
	// AsyncPipelinePop); nullptr if a stage has no module.
	PendingPipeline* StartPending(const GraphicsPipelineKey& key, const DrawRenderState& state, bool first,
	                              bool blocking = false);
	// KYTY_COMPILE_LOG: a skipped key's age and queue position (A/Q/X lines).
	void LogSkip(PendingPipeline& job, bool may_skip);
	// KYTY_ASYNC_TESS: a tessellation key, skipped without cap and queued after the capped ones.
	[[nodiscard]] bool AsyncUncapped(const PendingPipeline& job) const;
	// Its turn among the skipped keys (AsyncPipelineTurn). Called by the workers too.
	[[nodiscard]] uint32_t AsyncTurn(const PendingPipeline& job) const;
	// The pipeline of a pending key: created inline if no worker took it yet, else waited for.
	void TakePending(PendingPipeline& job);
	// KYTY_PIPELINE_WAIT_SCAN: hands `key` to a worker and prefetches the queued draws until it is
	// created (inline when no worker is free). Null: not started (a stage module is missing).
	std::shared_ptr<PendingPipeline> CreateWhileScanning(const GraphicsPipelineKey& key, const DrawRenderState& state);
	// Loads the shader store: its modules, then its pipelines, created on several threads.
	void WarmUp(const std::filesystem::path& path);
	void WaitWarmUp() {
		if (m_warm_up.joinable()) [[unlikely]] {
			JoinWarmUp();
		}
	}
	void JoinWarmUp();
	// Creates the handle module of a module loaded from the shader store, if it has none.
	void LoadStoredModule(const ShaderModule* module);
};

void LogPipelineTrace(const char* phase, uint64_t vertex_program_id, uint64_t pixel_program_id);
// Driver pipeline-cache outcome of the latest CreatePipelineInternal call on this thread, from
// pipeline creation feedback (core in Vulkan 1.3). `valid` is false when the driver did not report.
[[nodiscard]] PipelineCacheFeedback LastPipelineCacheFeedback() noexcept;
// Pipelines created by this thread are left out of the performance counters (shader store warm-up).
void SetPipelineCreationQuiet(bool quiet) noexcept;
// `vertex_stages`: VS, mesh or LS/HS/TES; `pixel` is null without a pixel stage. `cached_only` (needs
// pipeline_cache_control_enabled): false, with `pipeline` left empty, when the driver would have to compile.
bool CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const PipelineRenderingState&        rendering,
                            const PipelineVertexInputState&      vertex_input,
                            const PipelineStaticParameters&      static_params,
                            std::span<const ShaderModule* const> vertex_stages,
                            const ShaderModule* pixel, vk::PipelineCache driver_cache,
                            bool cached_only = false);
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderModule& compute, vk::PipelineCache driver_cache,
                            bool dispatch_base = false);
// Appends the native descriptor bindings of `program` for `stage`, as pipeline layouts list them.
void AddLayoutBindings(std::vector<vk::DescriptorSetLayoutBinding>&    descriptor_bindings,
                       const ShaderRecompiler::IR::CompiledShaderInfo& program,
                       vk::ShaderStageFlagBits                         stage);
// The first stage (bit index of vk::ShaderStageFlagBits) whose running per-stage descriptor counts
// exceed `limits`, in binding order; pipeline creation stops the emulator on it.
struct DescriptorStageExcess {
	uint32_t stage     = 0;
	uint64_t buffers   = 0;
	uint64_t resources = 0;
	uint64_t samplers  = 0;
};
[[nodiscard]] std::optional<DescriptorStageExcess> FindDescriptorStageExcess(
    std::span<const vk::DescriptorSetLayoutBinding> bindings, const vk::PhysicalDeviceLimits& limits);
// The host format of each vertex input attribute of a VS or LS program.
std::vector<vk::Format> VertexInputFormats(const ShaderVertexInputInfo&                    input_info,
                                           const ShaderRecompiler::IR::CompiledShaderInfo& program);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
