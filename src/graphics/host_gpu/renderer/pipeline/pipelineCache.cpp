#include <optional>
#include <stdexcept>
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/driverCachePolicy.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/pipeline/shaderStore.h"

#include "common/assert.h"
#include "common/guestMemory.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/pipeline/polygonMode.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/shader/shaderPretranslate.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <cinttypes>
#include <deque>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fmt/format.h>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <spirv-tools/libspirv.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics {

namespace {

// The compiled info, with the host subgroup size of a workgroup program (two guest lanes per
// invocation on 32-lane subgroups); compute pipelines require that size.
ShaderRecompiler::IR::CompiledShaderInfo TakeCompiledInfo(ShaderRecompiler::IR::Program&&      program,
                                                          const ShaderRecompiler::CompileOptions& options) {
	auto info = std::move(program).TakeCompiledInfo();
	if (const auto* workgroup = ShaderWorkgroupInput(options.stage, options.input_info)) {
		info.subgroup_size = std::min(info.wave_size, workgroup->host_subgroup_size);
	}
	return info;
}

// GPU capture: the guest bytes the SRT walk loads, walked again while recording (the walk itself
// keeps only the reads a specialization needs).
void CaptureSrtReads(const ShaderRecompiler::IR::ResourcePlan& plan,
                     const ShaderRecompiler::IR::SrtRuntime& runtime, const auto& snapshot) {
	if (!GpuCapture::Recording()) return;
	std::vector<uint32_t>                      flat;
	std::vector<std::pair<uint64_t, uint64_t>> reads;
	(void)ShaderRecompiler::IR::WalkSrt(plan, runtime, flat, &reads);
	reads.insert(reads.end(), snapshot.specialization_reads.begin(), snapshot.specialization_reads.end());
	for (const auto& [address, size]: reads) GpuCapture::Touch(address, size);
}

// Upstream uses 1 minute; here each vkGetPipelineCacheData stalls rendering 0.3-1 s in the driver,
// even off the creating thread, so keep the previous 5 minutes.
constexpr auto DriverCacheSaveInterval = std::chrono::minutes {5};

// Linked leaf bodies produce very deep IR value graphs: translate, plan and compile programs with
// linked calls on a large stack.
template <typename F>
void RunOnLinkedShaderStack(F&& work) {
	constexpr size_t LinkedShaderStackBytes = size_t {256} << 20u;
	// The caller blocks until the work is done; the work uses no thread-local state.
	Common::RunWithStack(LinkedShaderStackBytes, [](void* arg) {
		(*static_cast<std::remove_reference_t<F>*>(arg))();
	}, const_cast<void*>(static_cast<const void*>(&work)));
}

uint8_t RemapSourceAlphaFactor(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Alpha);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
		default: return factor;
	}
}

uint8_t RemapSourceAlphaToSrc1Color(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Color);
		default: return factor;
	}
}

std::string DriverCacheSignature(const vk::PhysicalDeviceProperties& properties) {
	constexpr char hex[] = "0123456789abcdef";
	std::string    uuid(VK_UUID_SIZE * 2, '0');
	for (size_t i = 0; i < VK_UUID_SIZE; i++) {
		uuid[i * 2]     = hex[properties.pipelineCacheUUID[i] >> 4u];
		uuid[i * 2 + 1] = hex[properties.pipelineCacheUUID[i] & 0xfu];
	}
	// Driver cache entries already distinguish shader code and pipeline state across builds.
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n",
	                   properties.vendorID, properties.deviceID, properties.driverVersion, uuid);
}

std::string PipelineCacheTitleId() {
	std::string title_id;
	if ((!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) &&
	    (!Loader::SystemContentParamSfoGetString("CONTENT_ID", &title_id) || title_id.empty())) {
		return {};
	}
	if (!std::ranges::all_of(title_id, [](unsigned char c) {
		    return std::isalnum(c) != 0 || c == '-' || c == '_';
	    })) {
		return {};
	}
	return title_id;
}

template <typename... Args>
void PipelineCacheLog(fmt::format_string<Args...> format, Args&&... args) {
	auto message = fmt::format(format, std::forward<Args>(args)...);
	message += '\n';
	Log::WriteToConsoleAndLog(message);
}

bool ReadShaderGuestMemory(void*, uint64_t address, std::span<uint32_t> values) {
	// Scalar and unformatted buffer dependencies use the same backing as native raw loads.
	// Image synchronization belongs to formatted buffer bindings, not these reads.
	GpuCapture::Touch(address, values.size_bytes());
	return !values.empty() &&
	       Libs::LibKernel::Memory::TryReadBufferBacking(address, values.data(), values.size_bytes());
}

// KYTY_SPEC_SHAPE_MEMO (default 1, read once): 1 keeps the specialization and the permutation of a cached program
// whose new descriptors have the fields that decide them (SpecializationShape); 2 rebuilds and compares them
// (differences counted, the first logged); 0 is off. KYTY_AB_FLAG=spec_shape_memo switches it between frames.
uint32_t SpecShapeMode() {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_SPEC_SHAPE_MEMO");
		const auto  m     = value != nullptr ? static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 2)) : 1u;
		if (value != nullptr) {
			std::printf("KYTY_SPEC_SHAPE_MEMO=%u%s\n", m,
			            Common::GuestMemory::base == 0 ? "" : " ignored: it needs unbiased guest memory");
		}
		return Common::GuestMemory::base == 0 ? m : 0u;
	}();
	return mode;
}

void DumpShaderSpirv(const char* stage_name, uint64_t shader_hash,
                     const std::vector<uint32_t>& spirv) {
	if (!Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / fmt::format("{:04d}_new_shader_{}_{:016x}.spv",
	                                                             id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(spirv.data(), spirv.size() * sizeof(uint32_t));
}

// KYTY_SHADER_DUMP_HASH=<hex> (diagnosis, default off): dump the code and the IR of that one shader.
// KYTY_COMPARE_SELECT_FOLD=0 keeps the compare-and-select forms of float-to-int conversions and of
// the buffer prefix guard. Read once.
bool CompareSelectFold() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_COMPARE_SELECT_FOLD");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

bool IsDumpedShader(uint64_t shader_hash) {
	static const uint64_t hash = [] {
		const char* value = std::getenv("KYTY_SHADER_DUMP_HASH");
		return value != nullptr ? std::strtoull(value, nullptr, 16) : 0;
	}();
	return hash != 0 && hash == shader_hash;
}

void DumpShaderOriginal(const char* stage_name, uint64_t shader_hash,
                        std::span<const uint32_t> code) {
	if (!Config::GraphicsDebugDumpEnabled() && !IsDumpedShader(shader_hash)) {
		return;
	}
	EXIT_IF(code.empty());
	static std::atomic_int id = 0;
	const auto path = Config::GetShaderLogFolder() / "original" /
	                  fmt::format("{:04d}_new_shader_{}_{:016x}.bin", id++, stage_name, shader_hash);
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(code.data(), code.size_bytes());
}

} // namespace

void WriteFatalShader(const void* context) {
	const auto& shader = *static_cast<const ShaderRecompiler::FatalShader*>(context);
	const auto  name   = fmt::format("shader_{:016x}.txt", shader.hash);
	const auto  path   = Config::GetShaderLogFolder() / "fatal" / name;
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		ShaderRecompiler::DescribeFatalShader(shader, [](std::string_view text) { Log::WriteToConsoleAndLog(text); });
		return;
	}
	bool header = true;
	ShaderRecompiler::DescribeFatalShader(shader, [&](std::string_view text) {
		if (std::exchange(header, false)) {
			Log::WriteToConsoleAndLog(fmt::format("{}decoded listing in <shader log folder>/fatal/{}\n", text, name));
		}
		file.Write(text.data(), static_cast<uint32_t>(text.size()));
	});
}

namespace {

bool ValidateShaderSpirv(const char* label, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled) {
	if (!Config::ShaderValidationEnabled()) {
		return true;
	}
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*,
	                                     const spv_position_t& position, const char* message) {
		messages += fmt::format("{}: {} ({}) {}\n", static_cast<int>(position.line),
		                        static_cast<int>(position.column), static_cast<int>(position.index),
		                        message);
	});
	spvtools::ValidatorOptions validator_options;
	validator_options.SetAllowOffsetTextureOperand(maintenance8_enabled);
	if (tools.Validate(spirv.data(), spirv.size(), validator_options)) {
		return true;
	}
	spvtools::SpirvTools disassembler(SPV_ENV_VULKAN_1_2);
	std::string          text;
	disassembler.Disassemble(spirv, &text,
	                         static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_NO_HEADER) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COMMENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_INDENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COLOR));
	LOGF_COLOR(Log::Color::BrightRed, "%s SPIR-V validation failed hash=0x%016" PRIx64 ":\n%s",
	           label, shader_hash, messages.c_str());
	LOGF("%s\n", text.c_str());
	return false;
}

// One sealed copy per replayed stage: its plan, shader base and user data, and the words its walk read.
struct FrozenGuestSrt {
	const void*                                             plan        = nullptr;
	uint64_t                                                shader_base = 0;
	std::vector<uint32_t>                                   user_data;
	std::vector<std::pair<uint64_t, std::vector<uint32_t>>> spans;
};
// The draw's frozen SRT copies, filled outside the render context lock and dropped after the draw.
thread_local std::vector<FrozenGuestSrt> t_frozen_guest_srt;
thread_local uint64_t t_frozen_failed_address = 0;
thread_local uint32_t t_frozen_failed_dwords  = 0;

// The copy sealed for this plan and lookup context; another stage's copy is never mixed in.
const FrozenGuestSrt* FindFrozenGuestSrt(const void* plan, uint64_t shader_base, std::span<const uint32_t> user_data) {
	const auto set = std::ranges::find_if(t_frozen_guest_srt, [&](const FrozenGuestSrt& frozen) {
		return frozen.plan == plan && frozen.shader_base == shader_base && std::ranges::equal(frozen.user_data, user_data);
	});
	return set == t_frozen_guest_srt.end() ? nullptr : &*set;
}

// The CPU read set of a biased lookup, with its first refused read for the refusal message, and the
// plan and context whose frozen copy, if any, it may serve.
struct GuestSrtReads {
	LibKernel::Memory::DirectCpuSrtReadSet set;
	uint64_t                               address = 0;
	uint32_t                               dwords  = 0;
	const ShaderRecompiler::IR::ResourcePlan* plan = nullptr;
	uint64_t                               shader_base = 0;
	std::span<const uint32_t>              user_data;
};

} // namespace

void BeginFrozenGuestSrt(const void* plan, uint64_t shader_base, std::span<const uint32_t> user_data) {
	std::erase_if(t_frozen_guest_srt, [&](const FrozenGuestSrt& frozen) { return frozen.plan == plan; });
	t_frozen_guest_srt.push_back({plan, shader_base, {user_data.begin(), user_data.end()}, {}});
}

bool ReadFrozenGuestSrt(void* reads, uint64_t address, std::span<uint32_t> words) {
	if (t_frozen_guest_srt.empty() || !static_cast<LibKernel::Memory::DirectCpuSrtReadSet*>(reads)->Read(address, words)) {
		if (t_frozen_failed_dwords == 0) {
			t_frozen_failed_address = address;
			t_frozen_failed_dwords  = static_cast<uint32_t>(words.size());
		}
		return false;
	}
	t_frozen_guest_srt.back().spans.emplace_back(address, std::vector<uint32_t>(words.begin(), words.end()));
	return true;
}

bool ServeFrozenGuestSrt(const void* plan, uint64_t shader_base, std::span<const uint32_t> user_data, uint64_t address, std::span<uint32_t> words) {
	const auto* set = FindFrozenGuestSrt(plan, shader_base, user_data);
	if (!set) return false;
	for (const auto& [start, frozen]: set->spans) {
		if (address < start || (address - start) % 4u != 0) continue;
		const uint64_t first = (address - start) / 4u;
		if (first > frozen.size() || words.size() > frozen.size() - first) continue;
		std::copy_n(frozen.begin() + static_cast<ptrdiff_t>(first), words.size(), words.begin());
		return true;
	}
	return false;
}

// The portable SRT walker serves this copy before its unmapped-load zero.
[[maybe_unused]] static const bool g_frozen_guest_srt_reader = (ShaderRecompiler::IR::SetCapturedLoadReader(&ServeFrozenGuestSrt), true);

void ClearFrozenGuestSrt() noexcept {
	t_frozen_guest_srt.clear();
	t_frozen_failed_address = 0;
	t_frozen_failed_dwords  = 0;
}

const char* GuestDmaKind(const ShaderRecompiler::IR::ResourcePlan& plan) noexcept {
	if (plan.info.bvh) return "bvh";
	if (std::ranges::any_of(plan.memory_info, [](const auto& memory) { return memory.kind == ShaderRecompiler::IR::ResourceKind::IndirectBuffer; })) return "indirect";
	return "address";
}

const char* GuestComputePlanRefusal(const ShaderRecompiler::IR::ResourcePlan& plan, bool dma_probe, bool projected_consumer, bool keep_bvh_probe) noexcept {
	if (!plan.srt_plan_complete) return "compute.plan.srt_incomplete";
	if (!plan.resource_tracking_complete) return "compute.plan.tracking_incomplete";
	// The portable walker's own bound.
	if (plan.value_storage.size() > 65536) return "compute.plan.values";
	// DMA (ResourceTracking): BVH node fetches, GPU-selected buffer descriptors and raw-address accesses read through the
	// device-address page table, at addresses the plan cannot bound, so no lease covers them.
	// The probe admits them with an empty table (BVH nodes too: they are read through get_bda_pointer); address
	// writes stay refused by the resource batch.
	if (plan.info.uses_dma && (!dma_probe || (projected_consumer && !(keep_bvh_probe && plan.info.bvh)))) {
		const std::string_view kind = GuestDmaKind(plan);
		return kind == "bvh" ? "compute.plan.dma_bvh" : kind == "indirect" ? "compute.plan.dma_indirect" : "compute.plan.dma_address";
	}
	// Translation-time reads did not pass through the projected consumer's read set.
	if (projected_consumer && !plan.source_reads.empty()) return "compute.plan.projected_source_reads";
	return nullptr;
}

bool ReplayGuestSrt(const GuestSrtReplay& replay,std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary) {
	using S = LibKernel::Memory::DirectCpuStatus;
	// Same order as the compute fallback: GPU authority first, one walk, then Seal. GPU_READ stays required.
	LibKernel::Memory::GpuCodeRefusal probe {};
	LibKernel::Memory::GpuCodeRefusalScope scope(probe);
	S    status       = S::Ready;
	bool materialized = false;
	for (;;) {
		probe = {};
		t_frozen_failed_address = 0;
		t_frozen_failed_dwords  = 0;
		BeginFrozenGuestSrt(replay.plan, replay.shader_base, replay.user_data);
		LibKernel::Memory::DirectCpuSrtReadSet reads;
		status = reads.BeginGpuRead(deadline,retry_at_packet_boundary);
		materialized = false;
		if (status == S::Ready) {
			const ShaderRecompiler::IR::SrtRuntime runtime {
			    .user_data                  = replay.user_data,
			    .shader_base                = replay.shader_base,
			    .userdata                   = &reads,
			    .read_specialization_memory = ReadFrozenGuestSrt,
			    .image_heap                 = replay.image_heap,
			    .null_descriptor_supported  = replay.null_descriptor_supported,
			    .eud_address                = replay.eud_address,
			    .eud_bytes                  = replay.eud_bytes,
			    .eud_sgpr                   = replay.eud_sgpr,
			    .eud_pointer_address        = replay.eud_pointer_address,
			};
			ShaderRecompiler::IR::ResourceSnapshot       resources;
			ShaderRecompiler::IR::ResourceSpecialization specialization;
			materialized = ShaderRecompiler::IR::MaterializeResources(*replay.plan, runtime, resources, specialization, replay.emulate_image_min_lod);
			status = reads.Status();
			if (status == S::Ready && materialized) status = reads.Seal();
		}
		const auto now=std::chrono::steady_clock::now();
		if ((status != S::RetryMutation && status != S::RetryAuthority) || now >= deadline) break;
		if (retry_at_packet_boundary) {
			RecordGuestDrawSrtRetry(probe,status,replay.hash,now);
			static std::atomic<unsigned> logged{0};
			if (logged.load(std::memory_order_relaxed)<32 && logged.fetch_add(1,std::memory_order_relaxed)<32)
				std::fprintf(stderr,"GUEST_DRAW_SRT_RETRY hash=%016llx status=%u site=%s\n",static_cast<unsigned long long>(replay.hash),unsigned(status),probe.site ? probe.site : "none");
			return false;
		}
		std::this_thread::yield();
	}
	if (status != S::Ready || !materialized) EXIT("GUEST_DRAW_REFUSED phase=srt_gpu hash=%016llx address=%llx dwords=%u status=%u site=%s materialized=%u reads=%zu user_data=%zu route=gpu\n", static_cast<unsigned long long>(replay.hash), static_cast<unsigned long long>(t_frozen_failed_address), t_frozen_failed_dwords, unsigned(status), probe.site != nullptr ? probe.site : "none", unsigned(materialized), replay.plan->srt_reads.size(), replay.user_data.size());
	return true;
}

std::size_t PipelineCache::GraphicsPipelineKeyHash::operator()(const GraphicsPipelineKey& key) const {
	std::size_t hash = 0;
	PipelineKeyHash::Mix(hash, key.rendering.color_count);
	for (uint32_t i = 0; i < key.rendering.color_count; i++) {
		PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.color_formats[i]));
	}
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.depth_format));
	PipelineKeyHash::Mix(hash, static_cast<uint32_t>(key.rendering.stencil_format));
	PipelineKeyHash::Mix(hash, key.rendering.depth_feedback ? 1u : 0u);
	for (const auto id: key.vertex_shader_ids) {
		PipelineKeyHash::Mix(hash, id);
	}
	PipelineKeyHash::Mix(hash, key.ps_shader_id);
	PipelineKeyHash::Mix(hash, key.vertex_input.binding_count);
	for (uint32_t i = 0; i < key.vertex_input.binding_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].stride);
		PipelineKeyHash::Mix(hash, key.vertex_input.bindings[i].instance);
	}
	PipelineKeyHash::Mix(hash, key.vertex_input.attribute_count);
	for (uint32_t i = 0; i < key.vertex_input.attribute_count; i++) {
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].offset);
		PipelineKeyHash::Mix(hash, key.vertex_input.attributes[i].binding);
	}
	PipelineKeyHash::Mix(hash, XXH3_64bits(&key.static_params, sizeof(key.static_params)));
	return hash;
}

struct PipelineCache::ProgramCache {
	struct ProgramKey {
		ShaderType            stage           = ShaderType::Unknown;
		uint64_t              hash            = 0;
		uint32_t              user_data_count = 0;
		uint32_t              code_size       = 0;
		std::vector<uint32_t> static_state;

		bool operator==(const ProgramKey&) const = default;
	};

	using Permutation = ShaderModule;

	// KYTY_PS_EMIT_ASYNC: a pixel permutation emitted (CompileProgram) by a pretranslation worker while
	// its draws are skipped. The worker owns copies of every input.
	struct PendingEmission {
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		ShaderRecompiler::IR::PushData::Window       push_data;
		uint64_t                                     first_skip = ASYNC_PIPELINE_NOT_SKIPPED;
		ShaderPixelInputInfo                         info {};
		std::vector<uint32_t>                        user_data;
		ShaderRecompiler::Spirv::Profile             profile;
		ShaderRecompiler::CompileOptions             options;
		ShaderRecompiler::TranslateResult            translated;
		ShaderRecompiler::CompileResult              result;
		// KYTY_PS_PREP_ASYNC: `translated` still packed; the worker keeps only the compiled info of
		// result.program and releases its IR.
		ShaderRecompiler::IR::PackedProgram                     packed;
		bool                                                    prep = false;
		std::optional<ShaderRecompiler::IR::CompiledShaderInfo> compiled;
		// KYTY_COMPILE_LOG: the queuing miss's start, class, translation key and draw-thread times.
		char     diag_class = 0;
		bool     diag_seen  = false;
		uint64_t diag_begin_us = 0, diag_key = 0, diag_prepare_us = 0, diag_queue_us = 0;
		// 0 queued, 1 emitting, 2 emitted, 3 failed (its worker retired).
		std::mutex              mutex;
		std::condition_variable done;
		int                     state = 0;

		void Run() {
			{
				std::scoped_lock lock(mutex);
				if (state != 0) return; // emitted by the draw thread meanwhile
				state = 1;
			}
			options.input_info.pixel = &info;
			options.user_data        = user_data;
			ShaderPretranslate::Unpack(translated, packed);
			result = ShaderRecompiler::CompileProgram(std::move(translated), options, specialization, push_data);
			if (prep) {
				compiled.emplace(TakeCompiledInfo(std::move(result.program), options));
				result.program = ShaderRecompiler::IR::Program();
			}
			std::scoped_lock lock(mutex);
			state = 2;
			done.notify_all();
		}
		void Fail() {
			std::scoped_lock lock(mutex);
			state = 3;
			done.notify_all();
		}
		// Draw thread: true once emitted (here if no worker took it), false if its worker retired.
		bool Wait() {
			Run(); // no-op if a worker took it first; then wait for that worker to publish result
			std::unique_lock lock(mutex);
			done.wait(lock, [this] { return state >= 2; });
			return state == 2;
		}
		bool Emitted() {
			std::scoped_lock lock(mutex);
			return state == 2;
		}
	};

	struct SourceEntry {
		SourceEntry(ShaderRecompiler::IR::ResourcePlan plan,
		            std::unique_ptr<ShaderRecompiler::ShaderSource> call_source)
		    : call_source(std::move(call_source)), resource_plan(std::move(plan)) {}

		std::span<const uint32_t> FunctionCode() const {
			return call_source
			    ? std::span<const uint32_t>(call_source->linked->code).subspan(call_source->code.size())
			    : std::span<const uint32_t>{};
		}

		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime) {
			const auto revision = call_source->revision;
			ShaderRecompiler::RefreshShaderSource(*call_source, runtime);
			skip_dispatch = call_source->unlinkable_call_pc != UINT32_MAX;
			if (skip_dispatch) return false;
			resource_plan.source_reads     = call_source->reads;
			resource_plan.call_table_reads = call_source->table_reads;
			return revision != call_source->revision;
		}

		template <bool HasCalls, typename Failed>
		Permutation* FindPermutation(const ShaderRecompiler::IR::SrtRuntime& runtime,
		                             ShaderRecompiler::IR::PushData::Window push_data, bool emulate_image_min_lod, const Failed& failed) {
			bool retry = false;
			ShaderRecompiler::IR::SpecializationShape* shape = nullptr;
			std::chrono::steady_clock::time_point      shape_begin {};
			if constexpr (!HasCalls) {
				if (SpecShapeMode() != 0) {
					if (PerfStats::Enabled()) shape_begin = std::chrono::steady_clock::now();
					if (!PerfStats::AbOff("spec_shape_memo")) {
						shape        = &spec_shape;
						shape->check = SpecShapeMode() == 2;
					} else {
						spec_shape.valid = false; // this lookup writes `specialization` without it
					}
				}
			}
			if (!ShaderRecompiler::IR::MaterializeResources(resource_plan, runtime, resources,
			                                                specialization, emulate_image_min_lod, &retry, shape)) {
				if (!retry) failed(resource_plan);
				// The write overlaps the function table this link was resolved from. Skip this
				// dispatch; the next refresh re-reads the table and re-links.
				skip_dispatch = true;
				return nullptr;
			}
			CaptureSrtReads(resource_plan, runtime, resources);
			const auto fits = [&push_data](const Permutation& candidate) {
				const auto& layout = candidate.program.bindings;
				return layout.push_data_start_dword ==
				       push_data.StartFor(layout.ShaderDataDwords(), candidate.program.stage);
			};
			// Always goes with the specialization the shape vouches for.
			Permutation* const shaped = shape != nullptr && shape->same && shape_permutation != nullptr &&
			                                    fits(*shape_permutation)
			                                ? shape_permutation : nullptr;
			if (shaped != nullptr && !shape->check) {
				NoteSpecShape(shape, shape_begin, false);
				return shaped;
			}
			for (auto& candidate: permutations) {
				if (!fits(candidate) || candidate.specialization != specialization) continue;
				if constexpr (HasCalls) {
					if (!std::ranges::equal(candidate.function_code, FunctionCode())) continue;
				} else if (SpecShapeMode() != 0) {
					NoteSpecShape(shape, shape_begin, shaped != nullptr && shaped != &candidate);
					shape_permutation = &candidate;
				}
				return &candidate;
			}
			if constexpr (!HasCalls) {
				if (SpecShapeMode() != 0) NoteSpecShape(shape, shape_begin, shaped != nullptr);
				shape_permutation = nullptr; // none goes with this specialization yet
			}
			return nullptr;
		}

		// KYTY_SPEC_SHAPE_MEMO: accounts one lookup; no `shape` in the off arm of KYTY_AB_FLAG. `other`: the
		// permutation kept for the same shape is not the one the search gives.
		void NoteSpecShape(const ShaderRecompiler::IR::SpecializationShape* shape,
		                   std::chrono::steady_clock::time_point begin, bool other) const {
			using PerfStats::Counter;
			if (shape != nullptr && (shape->differs || other)) {
				PerfStats::Add(Counter::SpecShapeDiffs, 1);
				static uint32_t logged = 0;
				if (logged++ < 32) {
					std::printf("Specialization shape mismatch: shader=%016" PRIx64 " stage=%u list=%d permutation=%d\n",
					            resource_plan.shader_hash, static_cast<uint32_t>(resource_plan.stage),
					            shape->differs ? 1 : 0, other ? 1 : 0);
				}
			}
			if (!PerfStats::Enabled()) return;
			const bool same = shape != nullptr && shape->same;
			PerfStats::Add(shape == nullptr ? Counter::SpecShapeOff : same ? Counter::SpecShapeSame : Counter::SpecShapeOther, 1);
			PerfStats::Add(shape == nullptr ? Counter::SpecShapeOffNs : same ? Counter::SpecShapeSameNs : Counter::SpecShapeOtherNs,
			               static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			                                         std::chrono::steady_clock::now() - begin).count()));
			if (shape != nullptr && !shape->direct.value_or(true)) PerfStats::Add(Counter::SpecShapeTables, 1);
		}

		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		ShaderRecompiler::IR::ResourcePlan           resource_plan;
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		// A deque: KYTY_CP_PIPELINE records keep pointers to permutations while later lookups add some.
		std::deque<Permutation>                     permutations;
		// KYTY_SPEC_SHAPE_MEMO: what `specialization` came from, and the permutation it gave.
		ShaderRecompiler::IR::SpecializationShape  spec_shape;
		Permutation*                               shape_permutation = nullptr;
		bool                                       skip_dispatch = false;
		// The shader store holds the plan, written with the first stored module.
		bool                                       plan_stored   = false;
		// KYTY_SHADER_STORE=2: the plan was loaded and is not checked yet.
		bool                                       plan_unverified = false;
		// Loaded programs: ShaderStoreProgram::plan_index + 1 until the first lookup reads the plan.
		uint32_t                                   store_plan      = 0;
		// KYTY_PS_EMIT_ASYNC: permutations being emitted by workers.
		std::vector<std::shared_ptr<PendingEmission>> pending;
		// KYTY_SRT_PROF: the previous lookup's permutation and input/output hashes.
		size_t   prof_permutation = SIZE_MAX;
		uint64_t prof_user_hash = 0, prof_desc_hash = 0, prof_flat_hash = 0;
		int64_t  prof_flat_needed = -1;
	};

	// KYTY_SRT_PROF: flattened SRT reads that descriptors, indirect selectors, resource-flow
	// conditions or uniform fills depend on; the others only feed values the shader reads.
	static uint32_t CountNeededFlatReads(const ShaderRecompiler::IR::ResourcePlan& plan) {
		using ShaderRecompiler::IR::Inst;
		using ShaderRecompiler::IR::Value;
		std::unordered_set<const Inst*> needed;
		std::vector<const Inst*>        stack;
		const auto push = [&](Value value) {
			if (value.IsEmpty()) return;
			const auto* inst = value.Resolve().TryInstruction();
			if (inst != nullptr && needed.insert(inst).second) stack.push_back(inst);
		};
		for (const auto& source: plan.descriptor_sources) {
			for (uint32_t i = 0; i < source.dword_count && i < source.dwords.size(); ++i) push(source.dwords[i]);
			if (source.indirect_descriptor) {
				push(source.indirect_descriptor->key_count);
				push(source.indirect_descriptor->selector_first);
				push(source.indirect_descriptor->selector_mask);
			}
		}
		for (const auto& block: plan.control_flow) push(block.condition);
		const auto& fill = plan.uniform_fill;
		push(fill.pattern_size);
		push(fill.element_count);
		for (const auto value: fill.values) push(value);
		while (!stack.empty()) {
			const auto* inst = stack.back();
			stack.pop_back();
			for (size_t i = 0; i < inst->NumArgs(); ++i) push(inst->Arg(i));
		}
		uint32_t count = 0;
		for (const auto& read: plan.srt_reads) {
			const auto* inst = read.value.IsEmpty() ? nullptr : read.value.Resolve().TryInstruction();
			count += inst != nullptr && needed.contains(inst) ? 1u : 0u;
		}
		return count;
	}

	// KYTY_SRT_PROF: accounts one lookup of a cached source (GPU thread).
	static void ProfileLookup(SourceEntry& entry, const Permutation* permutation,
	                          std::span<const uint32_t> user_data, uint64_t total_ns, uint64_t refresh_ns) {
		using PerfStats::Add;
		using PerfStats::Counter;
		auto& times = ShaderRecompiler::IR::t_materialize_times;
		Add(Counter::SrtLookups, 1);
		Add(Counter::SrtRefreshNs, refresh_ns);
		Add(Counter::SrtWalkNs, times.walk_ns);
		Add(Counter::SrtEvalNs, times.eval_ns);
		Add(Counter::SrtSpecNs, times.spec_ns);
		const auto split = refresh_ns + times.walk_ns + times.eval_ns + times.spec_ns;
		Add(Counter::SrtMatchNs, total_ns > split ? total_ns - split : 0);
		times = {};
		size_t index = SIZE_MAX;
		for (size_t i = 0; permutation != nullptr && i < entry.permutations.size(); i++) {
			if (&entry.permutations[i] == permutation) index = i;
		}
		Add(Counter::SrtMiss, permutation == nullptr ? 1 : 0);
		Add(Counter::SrtSamePerm, index != SIZE_MAX && index == entry.prof_permutation ? 1 : 0);
		Add(Counter::SrtMultiPerm, entry.permutations.size() > 1 ? 1 : 0);
		entry.prof_permutation = index;
		const auto& snapshot = entry.resources;
		const auto hash_values = [](const std::vector<ShaderRecompiler::IR::DescriptorValue>& values, uint64_t seed) {
			for (const auto& value: values) {
				seed = XXH3_64bits_withSeed(value.dwords.data(), sizeof(uint32_t) * value.dword_count, seed);
			}
			return seed;
		};
		const auto user_hash = XXH3_64bits(user_data.data(), user_data.size_bytes());
		const auto desc_hash = hash_values(snapshot.samplers, hash_values(snapshot.images, hash_values(snapshot.buffers, 1)));
		const auto flat_hash = XXH3_64bits(snapshot.flattened_srt.data(), snapshot.flattened_srt.size() * sizeof(uint32_t));
		Add(Counter::SrtUserSame, user_hash == entry.prof_user_hash ? 1 : 0);
		Add(Counter::SrtDescSame, desc_hash == entry.prof_desc_hash ? 1 : 0);
		Add(Counter::SrtFlatSame, flat_hash == entry.prof_flat_hash ? 1 : 0);
		entry.prof_user_hash = user_hash;
		entry.prof_desc_hash = desc_hash;
		entry.prof_flat_hash = flat_hash;
		const auto& plan  = entry.resource_plan;
		const auto  loads = plan.srt_memo_loads != UINT32_MAX ? plan.srt_memo_loads : 0u;
		Add(Counter::SrtLoads, loads);
		Add(Counter::SrtNoLoad, plan.srt_memo_loads == 0u ? 1 : 0);
		Add(Counter::SrtFlatWords, snapshot.flattened_srt.size());
		if (entry.prof_flat_needed < 0) entry.prof_flat_needed = CountNeededFlatReads(plan);
		Add(Counter::SrtFlatNeeded, static_cast<uint64_t>(entry.prof_flat_needed));
		Add(Counter::SrtFlatPlan, plan.srt_reads.size());
		const auto& info = plan.info;
		const auto& specialization = entry.specialization;
		uint64_t heap_images = 0, conv_images = 0;
		bool format_spec = false;
		for (const auto& image: info.images) heap_images += image.heap ? 1u : 0u;
		for (const auto& image: specialization.images) {
			conv_images += image.conversion_format != Prospero::BufferFormat::kInvalid ? 1u : 0u;
			format_spec |= image.conversion_format != Prospero::BufferFormat::kInvalid || image.cube ||
			               image.numeric_class != Prospero::TextureNumericClass::Unsupported;
		}
		for (const auto& buffer: specialization.buffers) {
			format_spec |= buffer.descriptor_format != Prospero::BufferFormat::kInvalid || buffer.packed_stride != 0u;
		}
		const auto buffers  = info.buffers.size();
		const auto images   = info.images.size();
		const auto samplers = info.samplers.size();
		Add(Counter::SrtBuffers, buffers);
		Add(Counter::SrtImages, images);
		Add(Counter::SrtHeapImages, heap_images);
		Add(Counter::SrtConvImages, conv_images);
		Add(Counter::SrtSamplers, samplers);
		Add(Counter::SrtNoResources, buffers + images + samplers == 0 ? 1 : 0);
		Add(Counter::SrtHeapOnly, images != 0 && heap_images == images && buffers + samplers == 0 ? 1 : 0);
		Add(Counter::SrtWithBuffers, buffers != 0 ? 1 : 0);
		Add(Counter::SrtWithImages, images > heap_images ? 1 : 0);
		Add(Counter::SrtWithSamplers, samplers != 0 ? 1 : 0);
		Add(Counter::SrtFormatSpec, format_spec ? 1 : 0);
	}

	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const {
			std::size_t hash = static_cast<std::size_t>(key.stage);
			PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash));
			if constexpr (sizeof(std::size_t) < sizeof(uint64_t)) {
				PipelineKeyHash::Mix(hash, static_cast<std::size_t>(key.hash >> 32u));
			}
			PipelineKeyHash::Mix(hash, key.user_data_count);
			PipelineKeyHash::Mix(hash, key.code_size);
			PipelineKeyHash::Mix(hash, key.static_state.size());
			// Bucket same-shape static variants by source. ProgramKey equality performs the one
			// exact state comparison needed on a stable hit without hashing the full state first.
			return hash;
		}
	};

	static constexpr std::size_t MaxStaticKeyWords = 32 + ShaderVertexInputInfo::RES_MAX * 6;

	// The stable id of a module: everything its SPIR-V depends on besides the host and the build.
	static uint64_t ModuleId(const ProgramKey& key, uint32_t push_data_start_dword,
	                         const ShaderRecompiler::IR::ResourceSpecialization& specialization,
	                         std::span<const uint32_t>                          function_code) {
		ShaderRecompiler::IR::Writer bytes;
		ShaderRecompiler::IR::IoAll(bytes, key.stage, key.hash, key.user_data_count, key.code_size,
		                            key.static_state, push_data_start_dword, specialization);
		bytes.Raw(function_code.data(), function_code.size_bytes());
		const auto id = XXH3_64bits(bytes.bytes.data(), bytes.bytes.size());
		return id != 0 ? id : 1; // 0 names an absent stage.
	}

	// `spirv`, when not null, receives the module's SPIR-V. `emitted` (KYTY_PS_EMIT_ASYNC): the
	// CompileProgram result of `translated`, done by a worker.
	Permutation CompilePermutation(const char*                                  stage_name,
	                               const ProgramKey&                            key,
	                               const ShaderRecompiler::CompileOptions&      options,
	                               ShaderRecompiler::TranslateResult            translated,
	                               ShaderRecompiler::IR::ResourceSpecialization specialization,
	                               ShaderRecompiler::IR::PushData::Window push_data,
	                               std::span<const uint32_t> function_code,
	                               std::vector<uint32_t>*    spirv,
	                               ShaderRecompiler::CompileResult* emitted = nullptr,
	                               std::optional<ShaderRecompiler::IR::CompiledShaderInfo>* compiled = nullptr) {
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::ShadersCompiled,
		                                         Common::DebugCounters::Counter::ShaderCompileNs,
		                                         Common::DebugCounters::Peak::ShaderCompileNs);
		const auto emit_begin = diag_log ? PerfStats::SteadyUs() : 0;
		auto result = emitted != nullptr ? std::move(*emitted)
		                                 : ShaderRecompiler::CompileProgram(std::move(translated), options,
		                                                                    specialization, push_data);
		if (diag_log) diag_emit_us = PerfStats::SteadyUs() - emit_begin;
		// KYTY_PS_PREP_ASYNC: the worker took the compiled info of the emitted program and released its IR.
		auto info = compiled != nullptr && compiled->has_value() ? std::move(**compiled)
		                                                         : TakeCompiledInfo(std::move(result.program), options);
		if (options.stage == ShaderType::Pixel) {
			// Pixel waves run in 64-lane amdvlk subgroups with no required size: record the guest
			// wave size and cross-lane use of every pixel shader.
			LOGF("PS lanes: hash=0x%016" PRIx64 " wave=%u shuffle=%d ballot=%d lid=%d\n",
			     options.shader_hash, info.wave_size,
			     info.info.subgroup_shuffle ? 1 : 0,
			     info.info.subgroup_ballot ? 1 : 0,
			     info.info.subgroup_local_invocation_id ? 1 : 0);
		}
		if (!ValidateShaderSpirv(options.dump_label, options.shader_hash, result.spirv,
		                         options.profile->maintenance8)) {
			DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
			EXIT("%s failed hash=0x%016" PRIx64 ": SPIR-V validation failed\n", options.dump_label,
			     options.shader_hash);
		}
		DumpShaderSpirv(stage_name, options.shader_hash, result.spirv);
		if (ShaderPretranslate::VerifyEnabled()) {
			last_spirv_hash = XXH3_64bits(result.spirv.data(), result.spirv.size() * sizeof(uint32_t));
		}

		const auto module_begin = diag_log ? PerfStats::SteadyUs() : 0;
		const auto module = CompileSPV(result.spirv, graphics.device);
		EXIT_IF(module == nullptr);
		if (diag_log) diag_module_us = PerfStats::SteadyUs() - module_begin;
		SetVulkanObjectNameF(graphics.device, module, "Kyty.Shader.{}[0x{:016x}]", stage_name,
		                     options.shader_hash);
		if (options.dump_ir) {
			LOGF("%s SPIR-V words=%" PRIu64 " wave_size=%u\n", options.dump_label,
			     static_cast<uint64_t>(result.spirv.size()), options.wave_size);
		}
		Permutation permutation {
		    .handle         = {.module = module},
		    .program        = std::move(info),
		    .specialization = std::move(specialization),
		    .function_code  = {function_code.begin(), function_code.end()},
		};
		permutation.handle.id = ModuleId(key, permutation.program.bindings.push_data_start_dword,
		                                 permutation.specialization, function_code);
		if (diag_log) {
			// M time module_id stage hash push_start function_words static=<words> B=<buffers>
			//   I=<images> S=<samplers>: what the module id hashes, to diff variants across launches.
			const auto& spec = permutation.specialization;
			std::string line = fmt::format("M {} {:016x} {} {:016x} {} {} static=", PerfStats::SteadyUs(),
			                               permutation.handle.id, static_cast<int>(key.stage), key.hash,
			                               permutation.program.bindings.push_data_start_dword,
			                               function_code.size());
			for (const auto word: key.static_state) line += fmt::format("{:x},", word);
			line += " B=";
			for (const auto& b: spec.buffers) {
				line += fmt::format("{:x}/{}/{:x}/{}{}/{:x}/{:x}/{}/{};", b.packed_stride,
				                    static_cast<int>(b.descriptor_format), b.descriptor_swizzle,
				                    b.zero_stride_oob ? 1 : 0, b.scalar_empty ? 1 : 0, b.indirect_root,
				                    b.indirect_mapping_offset, b.indirect_search_iterations,
				                    b.null_fallback ? 1 : 0);
			}
			line += " I=";
			for (const auto& i: spec.images) {
				line += fmt::format("{}/{}/{}/{}/{:x}/{:x}/{:x}/{}/{}{}/{}/{}/{}{};",
				                    static_cast<int>(i.numeric_class), static_cast<int>(i.dimension),
				                    i.mip_count, static_cast<int>(i.conversion_format), i.shader_swizzle,
				                    i.indirect_root, i.indirect_mapping_offset, i.indirect_search_iterations,
				                    i.cube ? 1 : 0, i.fmask ? 1 : 0, i.sample_min_lod, i.view_min_level,
				                    i.null_fallback ? 1 : 0, i.heap ? 1 : 0);
			}
			line += " S=";
			for (const auto& s: spec.samplers) {
				line += fmt::format("{:x}/{:x}/{};", s.indirect_root, s.indirect_mapping_offset,
				                    s.indirect_search_iterations);
			}
			PerfStats::CompileLogLine("%s", line.c_str());
		}
		// The inputs of these come from the stage's static key.
		if ((options.stage == ShaderType::Vertex || options.stage == ShaderType::Local) &&
		    options.input_info.vertex != nullptr) {
			permutation.vertex_formats = VertexInputFormats(*options.input_info.vertex,
			                                                permutation.program);
		} else if (options.stage == ShaderType::Pixel &&
		           options.input_info.pixel->parameter_mode == ShaderPixelParameterMode::Rectangle) {
			permutation.rect_parameters = RectListParameters(*options.input_info.pixel,
			                                                 permutation.program);
		} else if (options.stage == ShaderType::Mesh && options.input_info.vertex != nullptr) {
			permutation.mesh_task = options.input_info.vertex->indirect_draw;
		}
		if (spirv != nullptr) {
			*spirv = std::move(result.spirv);
		}
		return permutation;
	}

 ShaderProgram GetPreparedCompute(const ShaderParams& params,ShaderComputeInputInfo& input,const ComputeCpuSnapshot& cpu) {
  namespace IR=ShaderRecompiler::IR;
  if(!params.guest_snapshot || params.guest_snapshot!=cpu.code || !ComputeCodeSnapshotCurrent(*cpu.code) || params.user_data_count!=cpu.user_data_count || params.user_data!=cpu.user_data || cpu.has_address_writes || cpu.scratch_dwords || (cpu.plan.info.uses_dma && !GuestDmaProbe()) || cpu.plan.info.uses_gds || cpu.plan.info.uses_image_heap) throw std::runtime_error("GUEST_COMPUTE_REFUSED prepared_program");
  ProgramKey key{};key.stage=ShaderType::Compute;key.hash=params.hash;key.user_data_count=params.user_data_count;key.code_size=uint32_t(params.code.size());BuildStageStaticKey(input,key.static_state);key.static_state.push_back(0x41524d77u);
  auto entry=programs.find(key);
  const auto bind=[&](const Permutation& permutation) { if(permutation.program.has_address_writes) throw std::runtime_error("GUEST_COMPUTE_REFUSED prepared_program");input.stage={.program=&permutation.program,.resources=&cpu.resources,.handle=&permutation.handle,.module=&permutation};IR::PushData::Window window{};permutation.program.bindings.AdvancePushData(window,ShaderType::Compute);return permutation.handle; };
  if(entry!=programs.end()) {
   if(entry->second.resource_plan.info!=cpu.plan.info || entry->second.call_source || entry->second.skip_dispatch) throw std::runtime_error("GUEST_COMPUTE_REFUSED prepared_program");
   for(const auto& permutation:entry->second.permutations) if(permutation.specialization==cpu.specialization) return bind(permutation);
  }
  ShaderRecompiler::CompileOptions options{};options.stage=ShaderType::Compute;options.shader_hash=params.hash;options.wave_size=input.wave_size;options.user_data=std::span(cpu.user_data).first(cpu.user_data_count);options.input_info.compute=&input;options.profile=&profile;options.dump_ir=false;options.early_dump=false;options.dump_label="ShaderRecompiler CS guest owned";
  options.host_features={graphics.shader_buffer_int64_atomics_enabled,graphics.shader_cull_distance_enabled,graphics.subgroup_size,graphics.vertex_subgroups_supported,graphics.shader_resource_min_lod_enabled,graphics.shader_shared_int64_atomics_enabled};
  const auto source=ShaderRecompiler::PrepareShaderSource(params.code,options);
  if(source.unsupported_call_pc!=UINT32_MAX || !source.calls.empty()) throw std::runtime_error("GUEST_COMPUTE_REFUSED prepared_program");
  auto translated=ShaderRecompiler::TranslateProgram(params.code,options);
  auto plan=IR::ExtractResourcePlan(translated.program);
  if(plan.info!=cpu.plan.info || !plan.srt_plan_complete || !plan.resource_tracking_complete || translated.program.has_address_writes || translated.program.scratch_dwords!=cpu.scratch_dwords) throw std::runtime_error("GUEST_COMPUTE_REFUSED prepared_program");
  if(entry==programs.end()) entry=programs.try_emplace(key,std::move(plan),nullptr).first;
  entry->second.permutations.push_back(CompilePermutation("cs",key,options,std::move(translated),cpu.specialization,IR::PushData::Window{},{},nullptr));
  return bind(entry->second.permutations.back());
 }
	template <typename InputInfo>
	ShaderProgram Get(const ShaderParams& params, InputInfo& input_info,
	                  ShaderRecompiler::IR::PushData::Window& push_data) {
		EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0 && (!params.guest_snapshot || !ComputeCodeSnapshotCurrent(*params.guest_snapshot)));
		EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0 && !params.back_code.empty() && (!params.guest_back_snapshot || !ComputeCodeSnapshotCurrent(*params.guest_back_snapshot)));
		GuestSrtReads guest_reads;
		const auto user_data = std::span(params.user_data).first(params.user_data_count);
		ShaderRecompiler::IR::SrtRuntime runtime {
		    .user_data                  = user_data,
		    .shader_base                = params.Base(),
		    .read_specialization_memory = ReadShaderGuestMemory,
		    .image_heap                 = image_heap,
		    .null_descriptor_supported  = graphics.null_descriptor_enabled,
		    .eud_address                = params.guest_eud_address,
		    .eud_bytes                  = params.guest_eud_bytes,
		    .eud_sgpr                   = params.guest_eud_sgpr,
		    .eud_pointer_address        = params.guest_eud_pointer_address,
		};
		ShaderRecompiler::CompileOptions options {.wave_size = input_info.wave_size};
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			options.stage            = input_info.logical_stage;
			options.input_info.vertex = &input_info;
			options.user_data_base   = 8;
			if (options.stage == ShaderType::Mesh ||
			    options.stage == ShaderType::TessellationControl) {
				options.user_data_base = 0;
			}
			if (options.stage == ShaderType::Mesh) {
				options.wave_size = input_info.mesh.wave_size;
			}
		} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			options.stage            = ShaderType::Pixel;
			options.input_info.pixel = &input_info;
		} else {
			static_assert(std::is_same_v<InputInfo, ShaderComputeInputInfo>);
			options.stage              = ShaderType::Compute;
			options.input_info.compute = &input_info;
			runtime.workgroup_counts   = input_info.workgroup_counts;
			runtime.indirect_args_address = input_info.indirect_args_address;
		}
		if (Common::GuestMemory::base!=0) {
			runtime.userdata=&guest_reads;
			guest_reads.shader_base=params.Base();
			guest_reads.user_data=user_data;
			runtime.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) {
				// A walk replayed under GPU authority outside the lock left its frozen copy: served first.
				auto& reads=*static_cast<GuestSrtReads*>(owner);
				if (reads.plan && ServeFrozenGuestSrt(reads.plan,reads.shader_base,reads.user_data,address,words)) return true;
				if (reads.set.Read(address,words)) return true;
				if (!reads.dwords) { reads.address=address; reads.dwords=static_cast<uint32_t>(words.size()); }
				return false;
			};
		}
		using ReadStatus=LibKernel::Memory::DirectCpuStatus;
		const auto cpu_read_can_replay=[](ReadStatus status) {
			return status==ReadStatus::AccessDenied || status==ReadStatus::UnsupportedDomain ||
			       status==ReadStatus::RetryMutation || status==ReadStatus::RetryAuthority;
		};
		const auto replay_guest_reads=[&](const ShaderRecompiler::IR::ResourcePlan& plan,ReadStatus status) {
			PerfStats::Add(status==ReadStatus::AccessDenied ? PerfStats::Counter::SrtThrowDenied : status==ReadStatus::RetryMutation || status==ReadStatus::RetryAuthority ? PerfStats::Counter::SrtThrowRetry : PerfStats::Counter::SrtThrowOther,1);
			throw GuestSrtReplay{&plan,{user_data.begin(),user_data.end()},params.Base(),image_heap,graphics.null_descriptor_enabled,!graphics.image_view_min_lod_enabled,params.hash,guest_reads.address,guest_reads.dwords,unsigned(status),runtime.eud_address,runtime.eud_bytes,runtime.eud_sgpr,runtime.eud_pointer_address};
		};
		// Replay an unavailable CPU read outside the render-context lock.
		const auto materialize_failed=[&](const ShaderRecompiler::IR::ResourcePlan& plan) {
			EXIT_IF(Common::GuestMemory::base==0);
			const auto status=guest_reads.set.Status();
			if (options.stage!=ShaderType::Compute && cpu_read_can_replay(status)) {
				replay_guest_reads(plan,status);
			}
			EXIT("GUEST_DRAW_REFUSED phase=srt_materialize hash=%016llx address=%llx dwords=%u status=%u reads=%zu user_data=%zu route=cpu\n",static_cast<unsigned long long>(params.hash),static_cast<unsigned long long>(guest_reads.address),guest_reads.dwords,unsigned(status),plan.srt_reads.size(),user_data.size());
		};
		lookup_key.stage           = options.stage;
		lookup_key.hash            = params.hash;
		lookup_key.user_data_count = params.user_data_count;
		lookup_key.code_size       = static_cast<uint32_t>(params.code.size());
		BuildStageStaticKey(input_info, lookup_key.static_state);
		PerfStats::ScopedTimer program_timer(PerfStats::Counter::ProgramNs, PerfStats::Counter::ProgramCount);
		auto entry = programs.find(lookup_key);
		const auto bind = [&](const Permutation& permutation) {
            // Biased draws take buffers, images and samplers into the draw's resource batch; memory writes and scratch stay refused.
            // The flattened SRT is admitted: its words come from this draw's sealed reads and are uploaded as a copy. Its
            // indirect mappings select only snapshot descriptors, and the batch refuses an indirect buffer, an image heap
            // or a snapshot widened by candidates (compute.resources.buffer_domain, image_heap, snapshot_shape).
            if (Common::GuestMemory::base && (permutation.program.has_address_writes || permutation.program.scratch_dwords)) EXIT("GUEST_DRAW_REFUSED phase=translated_resources flattened_srt=%zu address_writes=%u scratch=%u\n",entry->second.resources.flattened_srt.size(),unsigned(permutation.program.has_address_writes),unsigned(permutation.program.scratch_dwords));
			if (Common::GuestMemory::base!=0) {
				const auto status=guest_reads.set.Seal();
				if (status!=ReadStatus::Ready) {
					if (options.stage!=ShaderType::Compute && guest_reads.plan &&
					    (cpu_read_can_replay(status) || status==ReadStatus::CoherenceUnavailable)) {
						static std::atomic_flag logged = ATOMIC_FLAG_INIT;
						if (!logged.test_and_set(std::memory_order_relaxed)) {
							std::fprintf(stderr,"GUEST_SHADER_SRT_SEAL_REPLAY hash=%016llx status=%u address=%llx dwords=%u\n",
							             static_cast<unsigned long long>(params.hash),unsigned(status),
							             static_cast<unsigned long long>(guest_reads.address),guest_reads.dwords);
						}
						replay_guest_reads(*guest_reads.plan,status);
					}
					EXIT("GUEST_SHADER_SRT_SEAL_REFUSED hash=%016llx status=%u\n",
					     static_cast<unsigned long long>(params.hash),unsigned(status));
				}
			}
			input_info.stage = {.program   = &permutation.program,
			                    .resources = &entry->second.resources,
			                    .handle    = &permutation.handle,
			                    .module    = &permutation};
			permutation.program.bindings.AdvancePushData(push_data, permutation.program.stage);
			return permutation.handle;
		};
		const char* label      = nullptr;
		const char* stage_name = nullptr;
		// The options of a translation, beyond those of the lookup.
		const auto finish_options = [&] {
			switch (options.stage) {
				case ShaderType::Vertex: label = "ShaderRecompiler VS"; stage_name = "vs"; break;
				case ShaderType::Mesh: label = "ShaderRecompiler MS"; stage_name = "ms"; break;
				case ShaderType::Local: label = "ShaderRecompiler LS"; stage_name = "ls"; break;
				case ShaderType::TessellationControl: label = "ShaderRecompiler HS"; stage_name = "hs"; break;
				case ShaderType::TessellationEvaluation: label = "ShaderRecompiler DS"; stage_name = "ds"; break;
				case ShaderType::Pixel: label = "ShaderRecompiler PS"; stage_name = "ps"; break;
				case ShaderType::Compute: label = "ShaderRecompiler CS"; stage_name = "cs"; break;
				default: EXIT("invalid pipeline shader stage\n");
			}
			options.profile     = &profile;
			options.shader_hash = params.hash;
			options.user_data   = user_data;
			options.back_code      = params.back_code;
			options.dump_ir     = Config::GetShaderLogDirection() != Config::LogDirection::Silent ||
			                      IsDumpedShader(params.hash);
			options.early_dump  = options.dump_ir;
			options.emit_debug_info = Config::GraphicsDebugDumpEnabled();
			options.function_table_calls = Config::FunctionTableCallsEnabled();
			options.dump_label  = label;
			options.host_features = {graphics.shader_buffer_int64_atomics_enabled,
			                         graphics.shader_cull_distance_enabled, graphics.subgroup_size,
			                         graphics.vertex_subgroups_supported, graphics.shader_resource_min_lod_enabled,
			                         graphics.shader_shared_int64_atomics_enabled};
		};
        const auto check_guest_plan=[&](const ShaderRecompiler::IR::ResourcePlan& plan) {
            // Descriptor and SRT reads go through guest_reads; the batch admits the resulting buffers and images.
            const bool unsupported_gds = plan.info.uses_gds && (plan.stage != ShaderType::Pixel || !plan.info.UsesOnlyGdsAppend());
            if (Common::GuestMemory::base && (!plan.source_reads.empty() || !plan.resource_tracking_complete || plan.info.uses_dma || unsupported_gds || plan.info.uses_image_heap)) EXIT("GUEST_DRAW_REFUSED phase=resource_plan source_reads=%zu tracking=%u dma=%u gds=%u image_heap=%u buffers=%zu images=%zu samplers=%zu\n",plan.source_reads.size(),unsigned(plan.resource_tracking_complete),unsigned(plan.info.uses_dma),unsigned(plan.info.uses_gds),unsigned(plan.info.uses_image_heap),plan.info.buffers.size(),plan.info.images.size(),plan.info.samplers.size());
        };
		bool source_changed = false;
		if (entry != programs.end()) {
			auto& cached = entry->second;
			if (cached.store_plan != 0) [[unlikely]] {
				LoadStoredPlan(cached, params, options, finish_options);
			}
            if (Common::GuestMemory::base && (cached.skip_dispatch || cached.call_source)) EXIT("GUEST_DRAW_REFUSED phase=callable_shader\n");
            check_guest_plan(cached.resource_plan);
			// A shader the SRT walker could not resolve at all is permanently unsupported. A linked
			// source is refreshed on every dispatch: a table that was empty (GPU-written or uploaded
			// after the pipeline was built) can become linkable later.
			if (cached.skip_dispatch && !cached.call_source) return {};
			PerfStats::ScopedTimer srt_timer(PerfStats::Counter::SrtNs);
			const bool prof = PerfStats::SrtProfEnabled();
			const auto prof_start = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
			uint64_t   refresh_ns = 0;
			ShaderRecompiler::IR::t_materialize_times = {.enabled = prof};
			Permutation* permutation = nullptr;
			guest_reads.plan = &cached.resource_plan;
			if (cached.call_source) {
				source_changed = cached.RefreshCallSource(runtime);
				if (prof) {
					refresh_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					                                       std::chrono::steady_clock::now() - prof_start).count());
				}
				if (!cached.skip_dispatch && !source_changed) permutation = cached.FindPermutation<true>(runtime, push_data, !graphics.image_view_min_lod_enabled, materialize_failed);
			} else {
				permutation = cached.FindPermutation<false>(runtime, push_data,
				                                            !graphics.image_view_min_lod_enabled, materialize_failed);
			}
			// Not linkable yet, or materialization rejected this dispatch (a write overlaps the table).
			if (cached.skip_dispatch) return {};
			if (prof) {
				ProfileLookup(cached, permutation, user_data,
				              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				                                        std::chrono::steady_clock::now() - prof_start).count()),
				              refresh_ns);
			}
			if (permutation != nullptr) {
				if (permutation->store_use_pending && store != nullptr) [[unlikely]] {
					permutation->store_use_pending = false;
					store->NoteUsedModule(permutation->handle.id);
					if (permutation->store_verify_pending) {
						finish_options();
						VerifyStored(*permutation, cached, params, options, push_data);
					}
				}
				return bind(*permutation);
			}
		}
		// Past the hit path: a fatal stop from here on writes this shader's listing.
		const ShaderRecompiler::FatalShader fatal_shader {
		    .stage = options.stage, .hash = params.hash, .code = params.code, .back_code = params.back_code};
		const Common::DbgReportContext fatal_context(WriteFatalShader, &fatal_shader);

		// KYTY_PS_EMIT_ASYNC: the permutation of this draw's specialization may be on a worker already.
		if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			if (entry != programs.end() && !entry->second.pending.empty()) {
				auto&      pending = entry->second.pending;
				const auto found   = std::ranges::find_if(pending, [&](const auto& job) {
					return job->specialization == entry->second.specialization &&
					       job->push_data.begin == push_data.begin && job->push_data.end == push_data.end;
				});
				if (found != pending.end()) {
					const auto job   = *found;
					const auto begin = diag_log ? PerfStats::SteadyUs() : 0;
					const bool emitted_now = job->Emitted();
					const auto take = PsEmitDecide(emitted_now, !emitted_now && MayDeferPixel(), job->first_skip,
					                               ps_defer != nullptr ? ps_defer->frame : 0);
					if (take == PsEmitPending::Skip) {
						ps_deferred = true;
						return {};
					}
					pending.erase(found);
					const auto wait_begin = take == PsEmitPending::Wait ? PerfStats::SteadyUs() : 0;
					const bool emitted    = job->Wait();
					if (take == PsEmitPending::Wait) {
						PerfStats::Add(PerfStats::Counter::PsEmitWaited, 1);
						PerfStats::Add(PerfStats::Counter::PsEmitWaitNs, (PerfStats::SteadyUs() - wait_begin) * 1000u);
					}
					if (emitted) {
						return FinishEmission(*job, entry->second, input_info, params, options, push_data, finish_options,
						                      bind, begin, wait_begin != 0 ? PerfStats::SteadyUs() - wait_begin : 0);
					}
					// Its worker retired on a fatal check: translated and emitted here, as without the option.
				}
			}
		}
		const bool tess_stage = options.stage == ShaderType::Local ||
		                        options.stage == ShaderType::TessellationControl ||
		                        options.stage == ShaderType::TessellationEvaluation;
		// KYTY_VS_PRETRANSLATE: a new vertex program goes the same way when its draw may be skipped (vs_defer);
		// a draw the rules keep still takes, or waits for, a worker's translation of its key.
		const bool vs_stage = options.stage == ShaderType::Vertex && ShaderPretranslate::VsEnabled();
		// KYTY_TESS_PRETRANSLATE: a new LS, HS or DS program is translated by a worker while its draw
		// is skipped (GetGraphicsPrograms); the next draw only emits it here.
		ShaderRecompiler::TranslateResult translated;
		bool                              pretranslated = false;
		uint64_t                          tess_take_us  = 0; // a taken translation's miss starts at its take (unpack)
		if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
			if (((tess_defer && tess_stage) || vs_stage) && entry == programs.end() && params.back_code.empty()) {
				tess_take_us = PerfStats::SteadyUs();
				finish_options();
				if (vs_stage) {
					// The pixel program sets raw_parameter_mask (a skipped pixel emission queues the vertex
					// program without it); only the emission reads it.
					const auto raw = std::exchange(input_info.raw_parameter_mask, 0u);
					BuildStageStaticKey(input_info, pretranslate_words);
					input_info.raw_parameter_mask = raw;
				} else {
					pretranslate_words = lookup_key.static_state;
				}
				pretranslate_words.insert(pretranslate_words.end(),
				                          {static_cast<uint32_t>(options.stage), params.user_data_count,
				                           lookup_key.code_size});
				const auto block = vs_stage ? VertexBlock() : std::nullopt;
				if (block && !tess_deferred) {
					ShaderPretranslate::NoteVsBlocked(*block);
				}
				const auto take = ShaderPretranslate::TakeTess(params.hash, pretranslate_words, params.code,
				                                               options, input_info, translated, tess_deferred,
				                                               tess_frame, !block);
				if (take == TessPretranslateTake::Pending || take == TessPretranslateTake::Queue) {
					tess_deferred = true;
					return {};
				}
				pretranslated = take == TessPretranslateTake::Ready;
			} else if (((tess_defer && tess_stage) || vs_stage) && tess_deferred) {
				// The draw is skipped and an earlier stage did not advance the push data cursor: a
				// translation here would be emitted at the wrong cursor. The next draw does it.
				return {};
			}
		}
		PerfStats::ScopedTimer recompile_timer(PerfStats::Counter::RecompileNs,
		                                       PerfStats::Counter::RecompileCount);
		const auto tess_begin = tess_stage && PerfStats::Enabled() ? (pretranslated ? tess_take_us : PerfStats::SteadyUs()) : 0;
		// KYTY_COMPILE_LOG: classify the miss (N new code, S new static state of known code, P new
		// resource permutation, C changed callee) and time its phases.
		const auto diag_begin = diag_log ? (pretranslated ? tess_take_us : PerfStats::SteadyUs()) : 0;
		char       diag_class = 0;
		bool       diag_translation_seen = false;
		uint64_t   diag_translation_key  = 0;
		if (diag_log) {
			const auto code_key = params.hash ^ (static_cast<uint64_t>(options.stage) << 58u);
			diag_class = entry != programs.end() ? (source_changed ? 'C' : 'P')
			             : diag_codes.contains(code_key) ? 'S' : 'N';
			diag_codes.insert(code_key);
			BuildStageTranslationKey(input_info, diag_words);
			AppendProgramTranslationKey(diag_words, options.stage, params.user_data_count,
			                            params.code.size(), params.back_code.size(), options.wave_size,
			                            options.user_data_base);
			diag_translation_key = XXH3_64bits_withSeed(
			    diag_words.data(), diag_words.size() * sizeof(uint32_t), params.hash);
			diag_translation_seen = !diag_translations.insert(diag_translation_key).second;
			diag_emit_us = diag_module_us = 0;
		}
		finish_options();
		LOGF("%s program: hash=0x%016" PRIx64 " base=0x%016" PRIx64 "\n", label, params.hash,
		     params.Base());
		DumpShaderOriginal(stage_name, options.shader_hash, params.code);
		// KYTY_SHADER_PRETRANSLATE: a pixel program without calls may have been translated by a
		// worker since its registration; only the per-draw specialization (emission) is left.
		std::optional<ShaderRecompiler::TranslateResult> verify_local;
		// KYTY_PS_PREP_ASYNC: a taken pixel program left packed, with the worker's plan and write flag.
		ShaderPretranslate::TakenPixel taken;
		bool                           ps_prep = false;
		const auto                     unpack  = [&] { ShaderPretranslate::Unpack(translated, taken.packed); };
		if (ShaderPretranslate::Enabled() && options.stage == ShaderType::Pixel &&
		    params.back_code.empty() &&
		    (entry == programs.end() || entry->second.call_source == nullptr)) {
			BuildStageTranslationKey(input_info, pretranslate_words);
			AppendProgramTranslationKey(pretranslate_words, options.stage, params.user_data_count,
			                            params.code.size(), params.back_code.size(), options.wave_size,
			                            options.user_data_base);
			ps_prep       = ShaderPretranslate::PrepEnabled() && !PerfStats::AbOff("ps_prep_async");
			pretranslated = ShaderPretranslate::Take(params.hash, pretranslate_words, params.code,
			                                         translated, ps_prep ? &taken : nullptr);
			ps_prep       = ps_prep && pretranslated;
			if (!pretranslated && options.user_data_base == 0) {
				ShaderPretranslate::Remember(params.hash, pretranslate_words, params.code,
				                             *options.input_info.pixel, params.user_data_count);
			}
		}
		if (pretranslated && ShaderPretranslate::VerifyEnabled()) {
			unpack();
			if (taken.plan) {
				const auto local = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
				ShaderPretranslate::NotePlanVerify(ShaderRecompiler::IR::SaveResourcePlan(local) ==
				                                   ShaderRecompiler::IR::SaveResourcePlan(*taken.plan));
			}
			verify_local = ShaderRecompiler::TranslateProgram(params.code, options);
			const bool equal = ShaderRecompiler::IR::ProgramToString(verify_local->program) ==
			                   ShaderRecompiler::IR::ProgramToString(translated.program);
			if (!equal) {
				ShaderPretranslate::NoteVerify(false);
				PipelineCacheLog("pretranslate verify: IR differs for {} 0x{:016x}", stage_name, params.hash);
				verify_local.reset();
			}
		}
		ShaderRecompiler::ShaderSource source;
		if (entry == programs.end() && !pretranslated) {
			source = ShaderRecompiler::PrepareShaderSource(params.code, options);
		}
		const auto diag_prepared = diag_log ? PerfStats::SteadyUs() : 0;
        if (Common::GuestMemory::base && (source.unsupported_call_pc!=UINT32_MAX || !source.calls.empty())) EXIT("GUEST_DRAW_REFUSED phase=callable_shader\n");
		if (source.unsupported_call_pc != UINT32_MAX) {
			PipelineCacheLog("!!! TEMPORARY COMPUTE DISPATCH SKIP !!! shader=0x{:016x} pc=0x{:08x} "
			                 "reason=unsupported GPU-selected callable target; rendering is incomplete",
			                 params.hash, source.unsupported_call_pc);
			programs.try_emplace(lookup_key, ShaderRecompiler::IR::ResourcePlan{}, nullptr)
			    .first->second.skip_dispatch = true;
			return {};
		}
		auto* current = entry == programs.end() ? &source : entry->second.call_source.get();
		if (pretranslated) {
			// translated already holds the program.
		} else if (current != nullptr) {
			if (!current->calls.empty()) {
				if (entry == programs.end()) ShaderRecompiler::RefreshShaderSource(*current, runtime);
				if (current->unlinkable_call_pc != UINT32_MAX) {
					PipelineCacheLog("!!! COMPUTE DISPATCH SKIP !!! shader=0x{:016x} pc=0x{:08x} "
					                 "reason=GPU-selected callable cannot be linked yet; rendering is incomplete",
					                 params.hash, current->unlinkable_call_pc);
					// Keep the source: a later refresh re-reads the table and may be able to link.
					if (entry == programs.end()) {
						entry = programs.try_emplace(lookup_key, ShaderRecompiler::IR::ResourcePlan{},
						    std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source))).first;
					}
					entry->second.skip_dispatch = true;
					return {};
				}
				RunOnLinkedShaderStack([&] {
					translated = ShaderRecompiler::TranslateProgram(current->linked->decoded, options);
				});
				translated.program.source_reads = current->reads;
			} else {
				translated = ShaderRecompiler::TranslateProgram(current->decoded, options);
			}
		} else {
			translated = ShaderRecompiler::TranslateProgram(params.code, options);
		}
		const auto diag_translated = diag_log ? PerfStats::SteadyUs() : 0;
		const auto tess_translated = tess_begin != 0 ? PerfStats::SteadyUs() : 0;
		// Plan extraction clones the descriptor and SRT value graphs recursively.
		const auto extract_plan = [&](const ShaderRecompiler::ShaderSource* linked) {
			ShaderRecompiler::IR::ResourcePlan plan;
			if (linked == nullptr) return ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
			RunOnLinkedShaderStack([&] { plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program); });
			plan.call_table_reads = linked->table_reads;
			return plan;
		};
		if (entry == programs.end()) {
			auto retained = !source.calls.empty() ? std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source)) : nullptr;
			// KYTY_PS_PREP_ASYNC: a pretranslated program has no retained source; its worker extracted the plan.
			auto plan = PsPrepTakesWorkerPlan(taken.plan.has_value(), retained != nullptr)
			                ? std::move(*taken.plan) : (unpack(), extract_plan(retained.get()));
			entry = programs.try_emplace(lookup_key, std::move(plan), std::move(retained)).first;
            check_guest_plan(entry->second.resource_plan);
			guest_reads.plan = &entry->second.resource_plan;
			bool retry = false;
			if (!ShaderRecompiler::IR::MaterializeResources(
			        entry->second.resource_plan, runtime, entry->second.resources,
			        entry->second.specialization, !graphics.image_view_min_lod_enabled, &retry)) {
				if (!retry) materialize_failed(entry->second.resource_plan);
				entry->second.skip_dispatch = true;
				return {};
			}
			CaptureSrtReads(entry->second.resource_plan, runtime, entry->second.resources);
		} else if (source_changed) {
			unpack();
			entry->second.resource_plan = extract_plan(entry->second.call_source.get());
			guest_reads.plan = &entry->second.resource_plan;
			if (const auto* permutation = entry->second.FindPermutation<true>(runtime, push_data, !graphics.image_view_min_lod_enabled, materialize_failed)) {
				return bind(*permutation);
			}
			if (entry->second.skip_dispatch) return {};
		}
		if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			// KYTY_PS_EMIT_ASYNC: a worker emits it; the draw is skipped meanwhile (GetGraphicsPrograms).
			if (ps_defer != nullptr && pretranslated && entry->second.call_source == nullptr &&
			    !ShaderPretranslate::VerifyEnabled() &&
			    !PsPrepWrites(ps_prep, taken.writes,
			                  [&] { return ShaderPretranslate::ProgramWritesAnything(translated.program); }) &&
			    MayDeferPixel()) {
				auto job            = std::make_shared<PendingEmission>();
				job->specialization = entry->second.specialization;
				job->push_data      = push_data;
				job->info           = input_info;
				job->info.stage     = {};
				job->user_data.assign(options.user_data.begin(), options.user_data.end());
				job->profile                  = profile;
				job->options                  = options;
				job->options.profile          = &job->profile;
				job->options.user_data        = {};
				job->options.back_code        = {};
				job->options.input_info.pixel = nullptr;
				job->translated               = std::move(translated);
				job->packed                   = std::move(taken.packed);
				job->prep                     = ps_prep;
				(void)AsyncPipelineMaySkip(job->first_skip, ps_defer->frame);
				if (diag_log) {
					job->diag_begin_us   = diag_begin;
					job->diag_class      = diag_class;
					job->diag_seen       = diag_translation_seen;
					job->diag_key        = diag_translation_key;
					job->diag_prepare_us = diag_prepared - diag_begin;
				}
				if (ShaderPretranslate::RunFirst([job] { job->Run(); }, [job] { job->Fail(); })) {
					if (diag_log) job->diag_queue_us = PerfStats::SteadyUs() - diag_begin;
					entry->second.pending.push_back(std::move(job));
					PerfStats::Add(PerfStats::Counter::PsEmitQueued, 1);
					ps_deferred = true;
					return {};
				}
				translated   = std::move(job->translated); // pretranslation stopped
				taken.packed = std::move(job->packed);
			}
		}
		unpack(); // emitted here
		if (verify_local) {
			// Emitted from the GPU thread's own translation with the same specialization.
			const auto check = ShaderRecompiler::CompileProgram(
			    std::move(*verify_local), options, entry->second.specialization, push_data);
			verify_spirv_hash = XXH3_64bits(check.spirv.data(), check.spirv.size() * sizeof(uint32_t));
		}
		// Programs with GPU-selected calls depend on their callees' current code: not stored.
		const bool store_module = store != nullptr && entry->second.call_source == nullptr;
		const auto compile = [&] {
			entry->second.permutations.push_back(CompilePermutation(
			    stage_name, lookup_key, options, std::move(translated), entry->second.specialization, push_data,
			    entry->second.FunctionCode(), store_module ? &store_spirv : nullptr));
		};
		// Later passes and SPIR-V emission walk the same deep graphs.
		if (entry->second.call_source != nullptr) {
			RunOnLinkedShaderStack(compile);
		} else {
			compile();
		}
		if (store_module) {
			StoreModule(entry->second, input_info, params, options);
		}
		if (verify_local) {
			const bool equal = verify_spirv_hash == last_spirv_hash;
			ShaderPretranslate::NoteVerify(equal);
			if (!equal) {
				PipelineCacheLog("pretranslate verify: SPIR-V differs for {} 0x{:016x}", stage_name, params.hash);
			}
		}
		if (diag_log) {
			const auto now = PerfStats::SteadyUs();
			// S time stage hash class translation_seen translation_key prepare_us translate_us
			//   emit_us module_us total_us program_id permutations pretranslated
			//   emitted_by_worker (KYTY_PS_EMIT_ASYNC: total_us = queuing + finishing draw-thread time)
			PerfStats::CompileLogLine(
			    "S %" PRIu64 " %s %016" PRIx64 " %c %d %016" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64
			    " %" PRIu64 " %" PRIu64 " %" PRIu64 " %zu %d 0",
			    diag_begin, stage_name, params.hash, diag_class, diag_translation_seen ? 1 : 0,
			    diag_translation_key, diag_prepared - diag_begin, diag_translated - diag_prepared,
			    diag_emit_us, diag_module_us, now - diag_begin,
			    entry->second.permutations.back().handle.id, entry->second.permutations.size(),
			    pretranslated ? 1 : 0);
		}
		NoteVertexWrites(options.stage, params.hash, entry->second.permutations.back());
		if (vs_stage && params.back_code.empty() &&
		    StageWritesAnything({.program = &entry->second.permutations.back().program}) &&
		    !VertexScanWrites(params.hash, params.code)) {
			ShaderPretranslate::NoteVsScanMissed();
		}

		if (tess_begin != 0) {
			using PerfStats::Counter;
			const auto index = static_cast<uint32_t>(options.stage) - static_cast<uint32_t>(ShaderType::Local);
			PerfStats::Add(static_cast<Counter>(static_cast<uint32_t>(Counter::TessMissLs) + index), 1);
			if (!pretranslated) {
				PerfStats::Add(static_cast<Counter>(static_cast<uint32_t>(Counter::TessInlineLs) + index), 1);
				PerfStats::Add(Counter::TessInlineNs, (tess_translated - tess_begin) * 1000u);
			}
			PerfStats::Add(Counter::TessMissNs, (PerfStats::SteadyUs() - tess_begin) * 1000u);
		}
		NoteCompiled(options.stage);
		const auto handle = bind(entry->second.permutations.back());
		if (pretranslated && tess_stage && StageWritesAnything(input_info.stage)) {
			ShaderPretranslate::NoteTessWrites();
		}
		return handle;
	}

	void NoteCompiled(ShaderType stage) {
		auto& counts = compiled;
		counts[static_cast<size_t>(stage)]++;
		// Guest geometry shaders are compiled through the host mesh stage.
		std::printf("Shaders: VS %u | PS %u | CS %u | GS %u | LS %u | HS %u | TES %u\n",
		            counts[static_cast<size_t>(ShaderType::Vertex)],
		            counts[static_cast<size_t>(ShaderType::Pixel)],
		            counts[static_cast<size_t>(ShaderType::Compute)],
		            counts[static_cast<size_t>(ShaderType::Mesh)],
		            counts[static_cast<size_t>(ShaderType::Local)],
		            counts[static_cast<size_t>(ShaderType::TessellationControl)],
		            counts[static_cast<size_t>(ShaderType::TessellationEvaluation)]);
	}


	// KYTY_PS_EMIT_ASYNC: vertex and mesh codes compiled or loaded, by stage and hash: true if one writes memory.
	static uint64_t VertexCodeKey(ShaderType stage, uint64_t hash) {
		return hash ^ (static_cast<uint64_t>(stage) << 58u);
	}
	void NoteVertexWrites(ShaderType stage, uint64_t hash, const Permutation& permutation) {
		if (stage != ShaderType::Vertex && stage != ShaderType::Mesh) return;
		auto& writes = vertex_writes[VertexCodeKey(stage, hash)];
		writes = writes || StageWritesAnything({.program = &permutation.program});
	}
	// True when that vertex or mesh code was compiled or loaded before (VertexMayWrite reads whether it writes).
	[[nodiscard]] bool VertexCodeKnown(ShaderType stage, uint64_t hash) const {
		return vertex_writes.contains(VertexCodeKey(stage, hash));
	}

	// KYTY_PS_EMIT_ASYNC: makes the module of a permutation a worker emitted and binds it.
	template <typename InputInfo, typename FinishOptions, typename Bind>
	ShaderProgram FinishEmission(PendingEmission& job, SourceEntry& source,
	                             InputInfo& input_info, const ShaderParams& params,
	                             ShaderRecompiler::CompileOptions&      options,
	                             ShaderRecompiler::IR::PushData::Window push_data, FinishOptions& finish_options,
	                             const Bind& bind, uint64_t begin_us, uint64_t wait_us) {
		finish_options();
		const char* stage_name   = "ps";
		const bool  store_module = store != nullptr;
		source.permutations.push_back(CompilePermutation(
		    stage_name, lookup_key, options, {}, source.specialization, push_data,
		    source.FunctionCode(), store_module ? &store_spirv : nullptr, &job.result, &job.compiled));
		if (store_module) {
			StoreModule(source, input_info, params, options);
		}
		const auto& module = source.permutations.back();
		if (StageWritesAnything({.program = &module.program})) {
			PerfStats::Add(PerfStats::Counter::PsEmitWrites, 1); // its draws were skipped: must stay 0
		}
		if (diag_log) {
			const auto finish_us = PerfStats::SteadyUs() - begin_us;
			PerfStats::CompileLogLine(
			    "S %" PRIu64 " %s %016" PRIx64 " %c %d %016" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64
			    " %" PRIu64 " %" PRIu64 " %" PRIu64 " %zu 1 1",
			    job.diag_begin_us, stage_name, params.hash, job.diag_class, job.diag_seen ? 1 : 0, job.diag_key,
			    job.diag_prepare_us, uint64_t {0}, wait_us + diag_emit_us, diag_module_us,
			    job.diag_queue_us + finish_us, module.handle.id, source.permutations.size());
		}
		NoteCompiled(ShaderType::Pixel);
		return bind(module);
	}

	// Reads the plan of a loaded program at its first lookup. Should the store fail to read it
	// back, the program is translated again for it: plans depend on the code and options only.
	template <typename FinishOptions>
	void LoadStoredPlan(SourceEntry& entry, const ShaderParams& params,
	                    ShaderRecompiler::CompileOptions& options, FinishOptions& finish_options) {
		const auto index = std::exchange(entry.store_plan, 0) - 1;
		if (store != nullptr &&
		    ShaderRecompiler::IR::LoadResourcePlan(store->ReadPlan(index), entry.resource_plan)) {
			return;
		}
		PipelineCacheLog("Shader store: cannot read back the plan of program 0x{:016x}, "
		                 "translating it", params.hash);
		finish_options();
		entry.resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(
		    ShaderRecompiler::TranslateProgram(params.code, options).program);
		entry.plan_unverified = false;
	}

	// The pretranslation id of a pixel program without a back stage (ShaderPretranslate).
	uint64_t PixelTranslationId(const ShaderPixelInputInfo& input_info, const ShaderParams& params,
	                            const ShaderRecompiler::CompileOptions& options) {
		BuildStageTranslationKey(input_info, store_words);
		AppendProgramTranslationKey(store_words, ShaderType::Pixel, params.user_data_count,
		                            params.code.size(), 0, options.wave_size, options.user_data_base);
		return XXH3_64bits_withSeed(store_words.data(), store_words.size() * sizeof(uint32_t),
		                            params.hash);
	}

	// Appends the module just compiled for `entry` to the shader store, after the program's plan if
	// the store does not hold it yet. Records are encoded here since modules and plans change later.
	template <typename InputInfo>
	void StoreModule(SourceEntry& entry, const InputInfo& input_info, const ShaderParams& params,
	                 const ShaderRecompiler::CompileOptions& options) {
		const auto& module = entry.permutations.back();
		store_record.stage           = lookup_key.stage;
		store_record.hash            = lookup_key.hash;
		store_record.user_data_count = lookup_key.user_data_count;
		store_record.code_size       = lookup_key.code_size;
		store_record.static_state    = lookup_key.static_state;
		if (!entry.plan_stored) {
			entry.plan_stored = store->AppendProgram({.stage           = lookup_key.stage,
			                      .hash            = lookup_key.hash,
			                      .user_data_count = lookup_key.user_data_count,
			                      .code_size       = lookup_key.code_size,
			                      .static_state    = lookup_key.static_state,
			                      .plan = ShaderRecompiler::IR::SaveResourcePlan(entry.resource_plan)});
		}
		store_record.module.handle          = module.handle;
		store_record.module.program         = module.program;
		store_record.module.specialization  = module.specialization;
		store_record.module.vertex_formats  = module.vertex_formats;
		store_record.module.rect_parameters = module.rect_parameters;
		store_record.module.mesh_task       = module.mesh_task;
		store_record.translation_id         = 0;
		if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
			if (params.back_code.empty()) {
				store_record.translation_id = PixelTranslationId(input_info, params, options);
			}
		}
		store_record.spirv = std::move(store_spirv);
		store->AppendModule(store_record);
		store_spirv = std::move(store_record.spirv);
	}

	// KYTY_SHADER_STORE=2: translates and emits a loaded module again and compares the result with
	// the store.
	void VerifyStored(Permutation& permutation, SourceEntry& entry, const ShaderParams& params,
	                  const ShaderRecompiler::CompileOptions& options, ShaderRecompiler::IR::PushData::Window push_data) {
		permutation.store_verify_pending = false;
		const auto stored = store->ReadSpirv(permutation.store_spirv - 1, permutation.handle.id);
		auto translated = ShaderRecompiler::TranslateProgram(params.code, options);
		bool plan_equal = true;
		if (std::exchange(entry.plan_unverified, false)) {
			plan_equal = ShaderRecompiler::IR::SaveResourcePlan(
			                 ShaderRecompiler::IR::ExtractResourcePlan(translated.program)) ==
			             ShaderRecompiler::IR::SaveResourcePlan(entry.resource_plan);
		}
		auto result = ShaderRecompiler::CompileProgram(std::move(translated), options,
		                                               permutation.specialization, push_data);
		const bool spirv_equal = !stored.empty() && result.spirv == stored;
		const auto info       = TakeCompiledInfo(std::move(result.program), options);
		ShaderRecompiler::IR::Writer fresh;
		ShaderRecompiler::IR::Writer loaded;
		ShaderRecompiler::IR::IoAll(fresh, info);
		ShaderRecompiler::IR::IoAll(loaded, permutation.program);
		const bool equal = plan_equal && spirv_equal && fresh.bytes == loaded.bytes;
		verify_checked++;
		if (!equal) {
			verify_failed++;
			PipelineCacheLog("Shader store verify: module {:016x} of {} 0x{:016x} differs (plan {}, "
			                 "SPIR-V {}, info {})",
			                 permutation.handle.id, options.dump_label, params.hash,
			                 plan_equal ? "same" : "differs",
			                 spirv_equal ? "same" : "differs",
			                 fresh.bytes == loaded.bytes ? "same" : "differs");
		}
		if (!equal || (verify_checked & 255u) == 0) {
			PipelineCacheLog("Shader store verify: {} modules checked, {} differ", verify_checked,
			                 verify_failed);
		}
	}

	ProgramCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap)
	    : graphics(graphics),
	      device(graphics.device),
	      image_heap(image_heap),
	      // AMD GPUs (vendor 0x1002) run NMin/NMax as v_min/v_max, which give the guest's NaN and
	      // signed-zero results; GLSL.std.450 alone does not order -0 below +0.
	      profile {.maintenance8 = graphics.maintenance8_enabled,
		           .native_float_min_max =
		               graphics.physical_device_properties.vendorID == 0x1002u,
		           .denorm_preserve_f32 = graphics.denorm_preserve_f32,
		           // v_cvt_u32/i32_f32 saturate and turn NaN into 0, as the guest's do.
		           .native_float_to_int =
		               graphics.physical_device_properties.vendorID == 0x1002u && CompareSelectFold(),
		           .select_prefix_guard = !CompareSelectFold(),
		           .device_clock_period_ps = graphics.device_clock_period_ps,
		           .subgroup_clock = graphics.subgroup_clock,
		           .storage_bounds = static_cast<ShaderRecompiler::Spirv::StorageBounds>(graphics.storage_bounds),
		           .storage_bounds_alignment = graphics.storage_bounds_alignment,
		           .storage_bounds_verify_address =
		               graphics.storage_bounds_verify ? graphics.storage_bounds_verify_address : 0u,
		           .r8_srgb_views   = graphics.r8_srgb_views,
		           .r8g8_srgb_views = graphics.r8g8_srgb_views,
		           .relaxed_float   = Config::RelaxedShaderFloatEnabled(),
		           .ray_query       = graphics.ray_query_enabled,
		           .early_and_late_fragment_tests = graphics.early_and_late_fragment_tests_enabled,
		           .native_f16_rte = graphics.f16_rte_native,
		           .dpp_row_xor    = graphics.dpp_row_xor,
		           .dpp_quad_ops   = graphics.dpp_quad_ops,
		           .nonwritable_buffers = [] {
			           // On unless KYTY_SPV_NONWRITABLE=0.
			           const char* value = std::getenv("KYTY_SPV_NONWRITABLE");
			           return value == nullptr || value[0] != '0';
		           }(),
		           .exec_branches  = graphics.exec_branches,
		           .single_wave_atomic_barrier = [] {
			           // Off unless KYTY_PS_ATOMIC_BARRIER=1.
			           const char* value = std::getenv("KYTY_PS_ATOMIC_BARRIER");
			           return value != nullptr && value[0] != '\0' && value[0] != '0';
		           }(),
		           .const_read_alias = [] {
			           // On unless KYTY_CONST_READ_ALIAS=0.
			           const char* value = std::getenv("KYTY_CONST_READ_ALIAS");
			           return value == nullptr || value[0] != '0';
		           }(),
		           .bary_interp_once = graphics.bary_interp_once,
		           .fence_joins_workgroup = graphics.fence_joins_workgroup} {
		lookup_key.static_state.reserve(MaxStaticKeyWords);
	}
	~ProgramCache() {
		for (const auto& [key, entry]: programs) {
			(void)key;
			for (const auto& permutation: entry.permutations) {
				graphics.device.destroyShaderModule(permutation.handle.module, nullptr);
			}
		}
	}

	std::unordered_map<ProgramKey, SourceEntry, ProgramKeyHash> programs;
	ProgramKey                                                  lookup_key;
	GraphicContext&                                             graphics;
	vk::Device                                                  device;
	ShaderRecompiler::IR::ImageHeapSource*                      image_heap;
	const ShaderRecompiler::Spirv::Profile                      profile;
	// Modules compiled per stage, without those loaded from the shader store.
	std::array<uint32_t, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> compiled {};
	// KYTY_COMPILE_LOG diagnostics (GPU thread).
	const bool                   diag_log = PerfStats::CompileLogEnabled();
	std::unordered_set<uint64_t> diag_codes;
	std::unordered_set<uint64_t> diag_translations;
	std::vector<uint32_t>        diag_words;
	uint64_t                     diag_emit_us   = 0;
	uint64_t                     diag_module_us = 0;
	// The shader store, when open (GPU thread).
	ShaderStore*          store = nullptr;
	ShaderStoreModule     store_record;
	std::vector<uint32_t> store_spirv;
	std::vector<uint32_t> store_words;
	uint64_t              verify_checked = 0;
	uint64_t              verify_failed  = 0;
	// KYTY_SHADER_PRETRANSLATE (GPU thread).
	std::vector<uint32_t> pretranslate_words;
	// KYTY_TESS_PRETRANSLATE (GetGraphicsPrograms): new tessellation stages may be left to a worker;
	// set when one was, and the draw is then skipped.
	bool     tess_defer    = false;
	bool     tess_deferred = false;
	uint64_t tess_frame    = 0; // guest frame of the draw (skip cap)
	// KYTY_PS_EMIT_ASYNC (GetGraphicsPrograms): the draw passes the cheap skip rules; the others are
	// checked at a pixel miss only (MayDeferPixel). `ps_deferred`: set when the draw is skipped.
	struct PsDeferRules {
		const PipelineCache*      owner;
		const HW::Context*        context;
		uint32_t                  colors;
		ShaderType                vertex_stage;
		uint64_t                  vertex_hash;
		uint64_t                  frame;
		std::span<const uint32_t> vertex_code;
		bool                      vertex_scan = false; // KYTY_VS_PRETRANSLATE may leave a new vertex code to a worker
	};
	const PsDeferRules* ps_defer    = nullptr;
	bool                ps_deferred = false;
	std::unordered_map<uint64_t, bool> vertex_writes;
	// KYTY_VS_PRETRANSLATE (GetGraphicsPrograms): the rules of a draw whose new vertex program may be left to a
	// worker (the draw is then skipped: tess_deferred). Set for the vertex lookup of a draw that passes the cheap
	// ones (a first lookup, no counting query, a pixel program that writes nothing).
	const PsDeferRules* vs_defer = nullptr;
	// KYTY_VS_PRETRANSLATE: vertex codes scanned before their translation, by hash: true if the code may write.
	mutable std::unordered_map<uint64_t, bool> vertex_scans;
	[[nodiscard]] bool VertexScanWrites(uint64_t hash, std::span<const uint32_t> code) const {
		const auto [found, inserted] = vertex_scans.try_emplace(hash);
		if (inserted) {
			ShaderRecompiler::Decoder::Program decoded;
			ShaderRecompiler::Decoder::DecodeProgram(code, decoded);
			found->second = ShaderRecompiler::Decoder::ProgramMayWriteMemory(decoded);
		}
		return found->second;
	}
	[[nodiscard]] bool VertexMayWrite(const PsDeferRules& rules) const {
		const auto found = vertex_writes.find(VertexCodeKey(rules.vertex_stage, rules.vertex_hash));
		return VertexCodeMayWrite(found != vertex_writes.end(), found != vertex_writes.end() && found->second,
		                          rules.vertex_scan, [&] { return VertexScanWrites(rules.vertex_hash, rules.vertex_code); });
	}
	[[nodiscard]] bool MayDeferPixel() const {
		return ps_defer != nullptr && !VertexMayWrite(*ps_defer) &&
		       ps_defer->owner->PsTargetsDrawnBefore(*ps_defer->context, ps_defer->colors);
	}
	// Why the draw of a new vertex program cannot be skipped while a worker translates it; none: it can.
	[[nodiscard]] std::optional<ShaderPretranslate::VsBlock> VertexBlock() const {
		using ShaderPretranslate::VsBlock;
		if (vs_defer == nullptr) return VsBlock::Rules;
		if (VertexMayWrite(*vs_defer)) return VsBlock::Writes;
		if (!vs_defer->owner->PsTargetsDrawnBefore(*vs_defer->context, vs_defer->colors)) return VsBlock::Targets;
		return std::nullopt;
	}
	uint64_t              verify_spirv_hash = 0;
	uint64_t              last_spirv_hash   = 0;
};

// KYTY_PIPELINE_PARALLEL (pipelineCache.h).
struct PipelineCache::PendingPipeline {
	GraphicsPipelineKey                key;
	std::array<const ShaderModule*, 3> stages {};
	uint32_t                           stage_count = 0;
	const ShaderModule*                pixel       = nullptr;
	Pipeline                           pipeline;
	PipelineCacheFeedback              feedback;
	// 0 queued, 1 being created, 2 created (set under the pool mutex by the workers).
	std::atomic<uint32_t>              state {0};
	// KYTY_ASYNC_PIPELINE: guest frame of the first skipped draw (the thread that owns m_pending).
	uint64_t                           first_skip = ASYNC_PIPELINE_NOT_SKIPPED;
	// For the workers (AsyncPipelineTurn): guest frame of the last skipped draw, and whether it came past the cap.
	std::atomic<uint64_t>              last_skip {ASYNC_PIPELINE_NOT_SKIPPED};
	std::atomic<bool>                  overdue {false};
	// KYTY_COMPILE_LOG: handed out by a skip miss (set before it is queued), last skip log frame (CP).
	bool                               skip_miss = false;
	bool                               blocking  = false; // in ParallelPool::blocking (the thread that owns m_pending)
	uint64_t                           log_frame = ASYNC_PIPELINE_NOT_SKIPPED;
};

struct PipelineCache::ParallelPool {
	std::mutex                                   mutex;
	std::condition_variable                      work;
	std::condition_variable                      done;
	std::deque<std::shared_ptr<PendingPipeline>> queue;
	// Keys a draw waits for, or is predicted to wait for (AsyncPipelinePop).
	std::deque<std::shared_ptr<PendingPipeline>> blocking;
	// KYTY_ASYNC_PIPELINE: keys whose draws are skipped, in first-skip order (AsyncPipelinePop). A
	// job may sit in several queues; the later pops find it taken.
	std::deque<std::shared_ptr<PendingPipeline>> skipped;
	// KYTY_PIPELINE_PROBE_THREADS: skipped keys the probe threads ask the driver cache for; a missing one
	// moves to `skipped`.
	std::deque<std::shared_ptr<PendingPipeline>> probes;
	std::condition_variable                      probe_work;
	uint32_t                                     running = 0;
	uint32_t                                     probing = 0;
	bool                                         stop    = false;
	std::vector<std::thread>                     threads;
	std::vector<std::thread>                     probe_threads;
	// A key whose draw is skipped, under `mutex`.
	void AddSkipped(std::shared_ptr<PendingPipeline> job) {
		if (probe_threads.empty()) {
			skipped.push_back(std::move(job));
			work.notify_one();
		} else {
			probes.push_back(std::move(job));
			probe_work.notify_one();
		}
	}
	// The thread that creates pipelines: handed out, then found created / being created / still queued.
	uint64_t prefetched = 0;
	uint64_t ready      = 0;
	uint64_t waited     = 0;
	uint64_t taken      = 0;
};

static uint32_t ParallelWorkers() {
	const char* value = std::getenv("KYTY_PIPELINE_PARALLEL");
	if (value != nullptr) return static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 16));
	// Default: half the hardware threads, 1..8, as the warm-up (8 from 16 threads up).
	return std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 8u);
}

// Threads that only create pipelines the driver cache holds, so that a burst of them (a view switch)
// does not wait behind the workers' compiles.
static uint32_t ProbeThreads() {
	const char* value = std::getenv("KYTY_PIPELINE_PROBE_THREADS");
	if (value != nullptr) return static_cast<uint32_t>(std::clamp(std::atoi(value), 0, 8));
#if defined(__APPLE__)
	return 0; // MoltenVK's cache holds the MSL only: Metal would still compile it.
#else
	// A quarter of the hardware threads, 1..4 (4 from 16 threads up): a miss costs about 15 ms, a hit 0.2 ms.
	return std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 4u);
#endif
}

PipelineCache::PipelineCache(GraphicContext&                         graphics,
                             ShaderRecompiler::IR::ImageHeapSource* image_heap)
    : m_graphics(graphics), m_program_cache(std::make_unique<ProgramCache>(graphics, image_heap)),
      m_next_driver_cache_save(std::chrono::steady_clock::now() + DriverCacheSaveInterval) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	InitializeDriverCache();
	m_cache_writer = std::jthread([this](std::stop_token stop) {
		std::unique_lock lock(m_cache_write_mutex);
		// Once stop is requested, a queued write still runs, then the wait returns false.
		while (m_cache_write_ready.wait(lock, stop, [this] { return m_cache_write_queued; })) {
			m_cache_write_queued = false;
			lock.unlock();
			WriteDriverCache();
			lock.lock();
		}
	});
	if (const auto workers = ParallelWorkers(); workers != 0) {
		m_pool = std::make_unique<ParallelPool>();
		for (uint32_t i = 0; i < workers; i++) {
			m_pool->threads.emplace_back([this] {
				SetPipelineCreationQuiet(true);
				auto&             pool = *m_pool;
				std::unique_lock lock(pool.mutex);
				for (;;) {
					pool.work.wait(lock, [&pool] {
						return pool.stop || !pool.blocking.empty() || !pool.skipped.empty() || !pool.queue.empty();
					});
					if (pool.stop) return;
					auto job = AsyncPipelinePop(pool.blocking, pool.skipped, pool.queue,
					                            [this](const auto& queued) { return AsyncTurn(*queued); });
					uint32_t queued = 0;
					if (!job->state.compare_exchange_strong(queued, 1)) continue; // taken inline
					pool.running++;
					lock.unlock();
					CreatePending(*job, true);
					lock.lock();
					pool.running--;
					job->state.store(2, std::memory_order_release);
					pool.done.notify_all();
				}
			});
		}
		PipelineCacheLog("Pipeline parallel: {} workers (KYTY_PIPELINE_PARALLEL)", workers);
		const char* async = std::getenv("KYTY_ASYNC_PIPELINE");
		m_async           = async == nullptr || std::strcmp(async, "0") != 0;
		if (m_async) PipelineCacheLog("Pipeline async: draws skipped while their pipeline is created (KYTY_ASYNC_PIPELINE)");
		if (const auto probes = m_async && m_graphics.pipeline_cache_control_enabled ? ProbeThreads() : 0; probes != 0) {
			for (uint32_t i = 0; i < probes; i++) m_pool->probe_threads.emplace_back([this] { ProbeSkipped(); });
			PipelineCacheLog("Pipeline probe: {} threads create the skipped draws' pipelines the driver cache holds "
			                 "(KYTY_PIPELINE_PROBE_THREADS)", probes);
		}
		const char* blocking_first = std::getenv("KYTY_PIPELINE_BLOCKING_FIRST");
		m_blocking_first = m_async && (blocking_first == nullptr || std::strcmp(blocking_first, "0") != 0);
		if (m_blocking_first) {
			PipelineCacheLog("Pipeline blocking first: the pipelines draws will wait for go ahead of the skipped draws' "
			                 "(KYTY_PIPELINE_BLOCKING_FIRST)");
		}
		const char* async_tess = std::getenv("KYTY_ASYNC_TESS");
		m_async_tess           = m_async && (async_tess == nullptr || std::strcmp(async_tess, "0") != 0);
		if (m_async_tess) PipelineCacheLog("Pipeline async: tessellation draws skipped until created, no cap, depth-only too (KYTY_ASYNC_TESS)");
		const char* shown_first = std::getenv("KYTY_ASYNC_SHOWN_FIRST");
		m_shown_first           = m_async && (shown_first == nullptr || std::strcmp(shown_first, "0") != 0);
		if (m_shown_first) {
			PipelineCacheLog("Pipeline async: the skipped draws still shown get their pipelines first "
			                 "(KYTY_ASYNC_SHOWN_FIRST)");
		}
		const char* ps_emit = std::getenv("KYTY_PS_EMIT_ASYNC");
		m_ps_emit_async = m_async && ShaderPretranslate::Enabled() && (ps_emit == nullptr || std::strcmp(ps_emit, "0") != 0);
		if (m_ps_emit_async) {
			PipelineCacheLog("Pixel emission async: new pre-translated pixel permutations emitted by workers, "
			                 "their draws skipped meanwhile (KYTY_PS_EMIT_ASYNC)");
		}
		const char* wait_scan = std::getenv("KYTY_PIPELINE_WAIT_SCAN");
		m_wait_scan           = m_async && (wait_scan == nullptr || std::strcmp(wait_scan, "0") != 0);
		if (m_wait_scan) {
			PipelineCacheLog("Pipeline wait scan: a pipeline the back thread waits for is created by a worker, "
			                 "the queued draws' pipelines started meanwhile (KYTY_PIPELINE_WAIT_SCAN)");
		}
		if (ShaderPretranslate::TessEnabled()) {
			PipelineCacheLog("Tess pretranslate: {} (KYTY_TESS_PRETRANSLATE)",
			                 m_async_tess ? "new LS/HS/DS translated by workers, their draws skipped meanwhile"
			                              : "inactive without KYTY_ASYNC_TESS");
		}
		if (ShaderPretranslate::VsEnabled()) {
			PipelineCacheLog("VS pretranslate: new vertex programs that cannot write memory translated by workers, "
			                 "their draws skipped meanwhile (KYTY_VS_PRETRANSLATE)");
		}
	}
	if (Common::GuestMemory::base && GetShaderStoreMode() != ShaderStoreMode::Off) {
		// Guest buffer admission metadata is transient and absent from the native disk format.
		PipelineCacheLog("Shader store: disabled for biased guest resource admission");
	} else if (graphics.storage_bounds_verify && GetShaderStoreMode() != ShaderStoreMode::Off) {
		// The verify shaders embed this launch's counter address.
		PipelineCacheLog("Shader store: disabled (KYTY_BOUNDS_MODE=2)");
	} else if (GetShaderStoreMode() != ShaderStoreMode::Off) {
		if (const auto title_id = PipelineCacheTitleId(); !title_id.empty()) {
			m_store   = std::make_unique<ShaderStore>();
			m_warm_up = std::thread([this, path = std::filesystem::path("_PipelineCache") /
			                                      (title_id + ".shaders")] { WarmUp(path); });
		}
	}
}

PipelineCache::~PipelineCache() {
	WaitWarmUp();
	Save();
	if (m_pool != nullptr) {
		{
			std::scoped_lock lock(m_pool->mutex);
			m_pool->stop = true;
		}
		m_pool->work.notify_all();
		m_pool->probe_work.notify_all();
		for (auto& thread: m_pool->threads) {
			thread.join();
		}
		for (auto& thread: m_pool->probe_threads) {
			thread.join();
		}
		for (const auto& [key, job]: m_pending) {
			(void)key;
			if (job->state.load(std::memory_order_acquire) == 2) {
				m_graphics.device.destroyPipeline(job->pipeline.pipeline, nullptr);
				m_graphics.device.destroyPipelineLayout(job->pipeline.pipeline_layout, nullptr);
				m_graphics.device.destroyDescriptorSetLayout(job->pipeline.descriptor_set_layout, nullptr);
			}
		}
		m_pending.clear();
		m_pool.reset();
	}
	auto destroy = [this](const auto& pipelines) {
		for (const auto& [key, pipeline]: pipelines) {
			(void)key;
			m_graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
			m_graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
			m_graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
		}
	};
	destroy(m_graphics_pipelines);
	destroy(m_compute_pipelines);
	destroy(m_compute_base_pipelines);
	m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
}

void PipelineCache::JoinWarmUp() {
	const auto start = std::chrono::steady_clock::now();
	m_warm_up.join();
	const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::steady_clock::now() - start)
	                        .count();
	if (waited > 0) {
		PipelineCacheLog("Shader store: first use waited {} ms for the warm-up", waited);
	}
}

void PipelineCache::WarmUp(const std::filesystem::path& path) {
	const auto start   = std::chrono::steady_clock::now();
	const auto elapsed = [&start] {
		return std::chrono::duration_cast<std::chrono::milliseconds>(
		           std::chrono::steady_clock::now() - start)
		    .count();
	};
	const auto host_key = ShaderStoreHostKey(m_graphics);
	if (host_key.empty()) {
		PipelineCacheLog("Shader store: disabled (the executable could not be read)");
		m_store.reset();
		return;
	}
	const bool verify = GetShaderStoreMode() == ShaderStoreMode::Verify;
	auto&      cache  = *m_program_cache;

	auto contents = m_store->Open(path, host_key);
	if (!m_store->IsOpen()) {
		PipelineCacheLog("Shader store: disabled (cannot write {})", Common::PathToString(path));
		m_store.reset();
		return;
	}
	const auto read_ms = elapsed();

	// Programs, then their modules. Loaded modules have no handle module: one is created for the
	// pipelines below and destroyed after them, and again when a new pipeline needs it, so that
	// modules this launch never builds a pipeline from hold no SPIR-V. Likewise a program's plan
	// is read at its first lookup.
	size_t dropped_modules = 0;
	for (auto& record: contents.programs) {
		ProgramCache::ProgramKey key {.stage           = record.stage,
		                              .hash            = record.hash,
		                              .user_data_count = record.user_data_count,
		                              .code_size       = record.code_size,
		                              .static_state    = std::move(record.static_state)};
		auto& entry = cache.programs
		                  .try_emplace(std::move(key), ShaderRecompiler::IR::ResourcePlan {}, nullptr)
		                  .first->second;
		entry.plan_stored     = true;
		entry.plan_unverified = verify;
		entry.store_plan      = record.plan_index + 1;
	}
	// Compute pipelines depend only on their module: prewarmed when it was used in enough launches.
	std::unordered_set<uint64_t> prewarm_compute;
	ProgramCache::ProgramKey     key;
	for (auto& record: contents.modules) {
		key.stage           = record.stage;
		key.hash            = record.hash;
		key.user_data_count = record.user_data_count;
		key.code_size       = record.code_size;
		key.static_state    = std::move(record.static_state);
		const auto entry    = cache.programs.find(key);
		if (entry == cache.programs.end()) {
			dropped_modules++;
			continue;
		}
		auto& module = record.module;
		if (record.uses >= ShaderStore::PrewarmUses) {
			prewarm_compute.insert(module.handle.id);
		}
		module.store_spirv          = record.spirv_index + 1;
		module.store_use_pending    = true;
		module.store_verify_pending = verify;
		entry->second.permutations.push_back(std::move(module));
		cache.NoteVertexWrites(entry->first.stage, entry->first.hash, entry->second.permutations.back());
	}
	contents.programs = {};
	contents.modules  = {};

	// Every module by id once no permutation vector grows any more; a slot creates the handle
	// module for the first pipeline that needs it and destroys it after the last.
	struct Slot {
		ShaderModule*         module = nullptr;
		std::once_flag        created;
		std::atomic<uint32_t> users {0};
	};
	std::deque<Slot>                   slots;
	std::unordered_map<uint64_t, Slot*> slot_by_id;
	size_t                             module_count = 0;
	for (auto& [program_key, entry]: cache.programs) {
		for (auto& module: entry.permutations) {
			if (module.store_spirv != 0) {
				auto& slot  = slots.emplace_back();
				slot.module = &module;
				slot_by_id.emplace(module.handle.id, &slot);
				module_count++;
			}
		}
	}
	const auto find = [&slot_by_id](uint64_t id) {
		const auto found = slot_by_id.find(id);
		return found != slot_by_id.end() ? found->second : nullptr;
	};

	// Pipelines used in enough launches, created on several threads. Graphics pipelines whose
	// state does not fit their modules are left out.
	struct Job {
		const ShaderStorePipeline* record = nullptr;
		std::array<Slot*, 3>       stages {};
		uint32_t                   stage_count = 0;
		Slot*                      pixel       = nullptr;
		Slot*                      compute     = nullptr;
		Pipeline                   pipeline;
		bool                       created = false;
	};
	std::vector<Job> jobs;
	jobs.reserve(contents.pipelines.size() + slots.size());
	size_t dropped_pipelines = 0;
	size_t later_pipelines   = 0;
	for (const auto& record: contents.pipelines) {
		if (record.uses < ShaderStore::PrewarmUses) {
			later_pipelines++;
			continue;
		}
		Job job {.record = &record};
		job.stage_count = record.vertex_ids[1] != 0 ? 3u : 1u;
		bool valid      = record.vertex_ids[0] != 0 && (record.vertex_ids[1] != 0) ==
		                                              (record.vertex_ids[2] != 0);
		for (uint32_t i = 0; valid && i < job.stage_count; i++) {
			job.stages[i] = find(record.vertex_ids[i]);
			valid         = job.stages[i] != nullptr;
		}
		if (valid && record.ps_id != 0) {
			job.pixel = find(record.ps_id);
			valid     = job.pixel != nullptr;
		}
		if (valid) {
			const auto& vertex   = *job.stages[0]->module;
			const bool  mesh     = vertex.program.stage == ShaderType::Mesh;
			const bool  tess     = job.stage_count == 3;
			const bool  rect     = !mesh && !tess &&
			                  record.static_params.topology == vk::PrimitiveTopology::ePatchList;
			valid = (mesh ? m_graphics.mesh_shader_enabled
			              : vertex.vertex_formats.size() == record.vertex_input.attribute_count) &&
			        (rect || tess) == (record.static_params.patch_control_points != 0) &&
			        record.rendering.color_count <= RENDER_COLOR_ATTACHMENTS_MAX;
		}
		if (!valid) {
			dropped_pipelines++;
			continue;
		}
		jobs.push_back(job);
	}
	// A compute pipeline depends only on its module.
	for (auto& slot: slots) {
		if (slot.module->program.stage == ShaderType::Compute) {
			if (prewarm_compute.contains(slot.module->handle.id)) {
				jobs.push_back({.compute = &slot});
			} else {
				later_pipelines++;
			}
		}
	}
	const auto job_slots = [](Job& job, auto&& visit) {
		for (uint32_t i = 0; i < job.stage_count; i++) {
			visit(*job.stages[i]);
		}
		if (job.pixel != nullptr) {
			visit(*job.pixel);
		}
		if (job.compute != nullptr) {
			visit(*job.compute);
		}
	};
	for (auto& job: jobs) {
		job_slots(job, [](Slot& slot) { slot.users++; });
	}
	std::atomic<size_t> created_modules {0};
	std::atomic<size_t> unreadable {0};
	const auto          acquire = [&](Slot& slot) {
        std::call_once(slot.created, [&] {
            auto&      module = *slot.module;
            const auto spirv  = m_store->ReadSpirv(module.store_spirv - 1, module.handle.id);
            if (!spirv.empty()) {
                module.handle.module = CompileSPV(spirv, m_graphics.device);
                created_modules++;
            }
        });
        return slot.module->handle.module != nullptr;
	};
	const auto release = [this](Slot& slot) {
		if (slot.users-- == 1) {
			m_graphics.device.destroyShaderModule(slot.module->handle.module, nullptr);
			slot.module->handle.module = nullptr;
		}
	};
	std::atomic<size_t> next_job {0};
	std::atomic<bool>   missed {false};
	const auto          work = [&] {
        SetPipelineCreationQuiet(true);
        for (size_t index = next_job++; index < jobs.size(); index = next_job++) {
            auto& job   = jobs[index];
            bool  ready = true;
            job_slots(job, [&](Slot& slot) { ready = acquire(slot) && ready; });
            if (!ready) {
                unreadable++;
            } else if (job.compute != nullptr) {
                CreatePipelineInternal(m_graphics, job.pipeline, *job.compute->module,
                                       m_driver_cache);
                job.created = true;
            } else {
                const auto&                        record = *job.record;
                std::array<const ShaderModule*, 3> stages {};
                for (uint32_t i = 0; i < job.stage_count; i++) {
                    stages[i] = job.stages[i]->module;
                }
                CreatePipelineInternal(m_graphics, job.pipeline, record.rendering,
                                       record.vertex_input, record.static_params,
                                       std::span(stages).first(job.stage_count),
                                       job.pixel != nullptr ? job.pixel->module : nullptr,
                                       m_driver_cache);
                job.pipeline.store_id = record.id;
                job.created           = true;
            }
            if (job.created) {
                if (const auto feedback = LastPipelineCacheFeedback(); !feedback.valid || !feedback.hit) {
                    missed = true;
                }
            }
            job_slots(job, release);
        }
        SetPipelineCreationQuiet(false);
	};
	// Several threads compiling pipelines at once trips a crash inside NVIDIA's
	// libnvidia-glvkspirv, so that driver warms up serially.
	const auto workers = m_graphics.physical_device_properties.vendorID == 0x10DEu
	                         ? 1u
	                         : std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 8u);
	std::vector<std::thread> threads;
	for (uint32_t i = 1; i < workers && i < jobs.size(); i++) {
		threads.emplace_back(work);
	}
	work();
	for (auto& thread: threads) {
		thread.join();
	}
	const auto destroy = [this](const Pipeline& pipeline) {
		m_graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
		m_graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
		m_graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
	};
	size_t created_graphics = 0;
	size_t created_compute  = 0;
	for (auto& job: jobs) {
		if (!job.created) {
			continue;
		}
		bool inserted = false;
		if (job.compute != nullptr) {
			inserted =
			    m_compute_pipelines.try_emplace(job.compute->module->handle.id, job.pipeline).second;
			created_compute += inserted ? 1 : 0;
		} else {
			const auto&         record = *job.record;
			GraphicsPipelineKey key {.rendering     = record.rendering,
			                         .ps_shader_id  = record.ps_id,
			                         .vertex_input  = record.vertex_input,
			                         .static_params = record.static_params};
			for (uint32_t i = 0; i < job.stage_count; i++) {
				key.vertex_shader_ids[i] = record.vertex_ids[i];
			}
			inserted = m_graphics_pipelines.try_emplace(key, job.pipeline).second;
			created_graphics += inserted ? 1 : 0;
		}
		if (!inserted) {
			destroy(job.pipeline);
		}
	}
	// Saved by the GPU thread, like the pipelines it creates.
	m_driver_cache_dirty = m_driver_cache_dirty || missed;
	cache.store          = m_store.get();
	const auto mb        = [](uint64_t bytes) { return static_cast<double>(bytes) / 1'000'000.0; };
	PipelineCacheLog(
	    "Shader store: {} {:.1f} MB for launch {} ({:.1f} MB live, {} dead records{}): {} programs, "
	    "{} modules, {} graphics and {} compute pipelines in {} ms (read {} ms, {} modules created "
	    "for them, {} workers, {} pipelines used in fewer launches left for later){}{}{}",
	    contents.header_match ? "loaded" : "started over", mb(contents.file_bytes), contents.launch,
	    mb(contents.live_bytes), contents.dead_records,
	    contents.compacting
	        ? (contents.over_cap ? ", over the size cap, compacting" : ", compacting")
	        : "",
	    cache.programs.size(), module_count, created_graphics, created_compute, elapsed(), read_ms,
	    created_modules.load(), workers, later_pipelines,
	    contents.kept_bytes != 0 && contents.kept_bytes != contents.file_bytes
	        ? fmt::format(", dropped a damaged tail of {} bytes",
	                      contents.file_bytes - contents.kept_bytes)
	        : std::string(),
	    dropped_modules + dropped_pipelines != 0
	        ? fmt::format(", left out {} modules and {} pipelines", dropped_modules,
	                      dropped_pipelines)
	        : std::string(),
	    unreadable != 0 ? fmt::format(", {} pipelines with unreadable modules", unreadable.load())
	                    : std::string());
}

void PipelineCache::LoadStoredModule(const ShaderModule* stage) {
	std::scoped_lock lock(m_module_mutex);
	if (stage == nullptr || stage->handle.module != nullptr || stage->store_spirv == 0) {
		return;
	}
	const auto& module = *stage;
	EXIT_IF(m_store == nullptr);
	const auto spirv = m_store->ReadSpirv(module.store_spirv - 1, module.handle.id);
	if (spirv.empty()) {
		EXIT("Shader store: cannot read module %016" PRIx64 " back; delete the title's .shaders "
		     "file in _PipelineCache\n",
		     module.handle.id);
	}
	// Program cache modules are not const; only their handle changes. With KYTY_CP_PIPELINE the
	// back thread sets it while the GPU thread may copy the handle in a lookup: pipelines read the
	// module itself (CreatePipelineInternal), never that copy's handle module.
	const_cast<ShaderModule&>(module).handle.module = CompileSPV(spirv, m_graphics.device);
	EXIT_IF(module.handle.module == nullptr);
	if ((++m_stored_modules_created & 255u) == 1) {
		PipelineCacheLog("Shader store: {} loaded modules created for new pipelines",
		                 m_stored_modules_created);
	}
}

void PipelineCache::InitializeDriverCache() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	if (KYTY_BUILD != KYTY_BUILD_RELEASE) {
		PipelineCacheLog("Vulkan pipeline cache: disabled (non-Release build)");
		return;
	}
	m_driver_cache_path     = std::filesystem::path("_PipelineCache") / (title_id + ".bin");
	const auto path         = Common::PathToString(m_driver_cache_path);
	const bool cache_exists = Common::File::IsFileExisting(m_driver_cache_path);
	if (cache_exists) {
		PipelineCacheLog("Vulkan pipeline cache: loading {}", path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initializing {}", path);
	}
	std::vector<uint8_t> initial_data;
	if (cache_exists) {
		Common::File file(m_driver_cache_path, Common::File::Mode::Read);
		const auto   file_size = file.IsInvalid() ? 0 : file.Size();
		const auto   signature = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
		if (file_size >= signature.size() + sizeof(uint64_t) &&
		    file_size <= std::numeric_limits<uint32_t>::max()) {
			std::string cached_signature(signature.size(), '\0');
			uint64_t    payload_hash = 0;
			initial_data.resize(file_size - signature.size() - sizeof(payload_hash));
			uint32_t signature_read = 0;
			uint32_t hash_read      = 0;
			uint32_t payload_read   = 0;
			file.Read(cached_signature.data(), static_cast<uint32_t>(cached_signature.size()),
			          &signature_read);
			file.Read(&payload_hash, sizeof(payload_hash), &hash_read);
			file.Read(initial_data.data(), static_cast<uint32_t>(initial_data.size()),
			          &payload_read);
			file.Close();
			if (signature_read != cached_signature.size() || hash_read != sizeof(payload_hash) ||
			    payload_read != initial_data.size() || cached_signature != signature ||
			    XXH3_64bits(initial_data.data(), initial_data.size()) != payload_hash) {
				initial_data.clear();
				PipelineCacheLog(
				    "Vulkan pipeline cache: invalidating {} (driver or data mismatch)",
				    path);
			} else {
				m_saved_payload_hash = payload_hash;
			}
		} else {
			file.Close();
			PipelineCacheLog("Vulkan pipeline cache: invalidating {} (invalid file size)", path);
		}
	}

	vk::PipelineCacheCreateInfo create {};
	create.initialDataSize = initial_data.size();
	create.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();
	auto result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	if (result != vk::Result::eSuccess && !initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: driver rejected {} ({}); starting empty", path,
		                 vk::to_string(result));
		initial_data.clear();
		create.initialDataSize = 0;
		create.pInitialData    = nullptr;
		result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	}
	if (result != vk::Result::eSuccess) {
		PipelineCacheLog("Vulkan pipeline cache: disabled ({})", vk::to_string(result));
		m_driver_cache = nullptr;
		return;
	}
	if (!initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: loaded {:.2f} MB from {}",
		                 static_cast<double>(initial_data.size()) / 1'000'000.0, path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initialized empty");
	}
}

void PipelineCache::CheckpointDriverCache(PipelineCacheFeedback feedback) {
	if (m_driver_cache == nullptr) {
		return;
	}
	// A pipeline the driver found in the pipeline cache adds nothing to it: only the others make the
	// next save worth its cost (the driver serializes the whole cache, then it is hashed and
	// rewritten). KYTY_PIPELINE_CACHE_SAVE_HITS=1 counts every creation.
	static const bool save_hits = [] {
		const char* value = std::getenv("KYTY_PIPELINE_CACHE_SAVE_HITS");
		return value != nullptr && value[0] == '1';
	}();
	if (!save_hits && feedback.valid && feedback.hit) {
		return;
	}
	m_driver_cache_dirty = true;
	if (!m_cache_writer.joinable()) {
		return; // stopped by Save(): the next Save() writes it
	}
	// The driver cache is internally synchronized (not EXTERNALLY_SYNCHRONIZED): the writer may
	// serialize it while workers and this thread create pipelines.
	if (const auto now = std::chrono::steady_clock::now(); now >= m_next_driver_cache_save) {
		m_driver_cache_dirty     = false;
		m_next_driver_cache_save = now + DriverCacheSaveInterval;
		{
			std::scoped_lock lock(m_cache_write_mutex);
			m_cache_write_queued = true;
		}
		m_cache_write_ready.notify_one();
	}
}

void PipelineCache::Save() {
	WaitWarmUp();
	if (m_pool != nullptr) {
		// The window saves at close, outside the thread that creates pipelines (render mutex held):
		// queued jobs stay pending (a lookup creates them inline) and running ones finish first.
		std::unique_lock lock(m_pool->mutex);
		m_pool->probes.clear();
		m_pool->done.wait(lock, [this] { return m_pool->probing == 0; }); // a miss joins `skipped`
		m_pool->blocking.clear();
		m_pool->queue.clear();
		m_pool->skipped.clear();
		m_pool->done.wait(lock, [this] { return m_pool->running == 0; });
		size_t unused = 0;
		for (const auto& [key, job]: m_pending) {
			(void)key;
			if (job->state.load(std::memory_order_acquire) == 2) {
				unused++;
				m_driver_cache_dirty = m_driver_cache_dirty || !job->feedback.valid || !job->feedback.hit;
			}
		}
		PipelineCacheLog("Pipeline parallel: {} handed to workers, used {} (created {}, being created {}, "
		                 "still queued {}), {} created and not used yet",
		                 m_pool->prefetched, m_pool->ready + m_pool->waited + m_pool->taken,
		                 m_pool->ready, m_pool->waited, m_pool->taken, unused);
	}
	// Then the writer: a write it runs finishes first, so the write below is the newest.
	if (m_cache_writer.joinable()) {
		m_cache_writer.request_stop();
		m_cache_writer.join();
	}
	if (m_driver_cache == nullptr || !m_driver_cache_dirty) {
		return;
	}
	m_driver_cache_dirty = false;
	WriteDriverCache();
}

void PipelineCache::WriteDriverCache() {
	const auto save_start = std::chrono::steady_clock::now();
	const auto elapsed_ms    = [&save_start] {
		return std::chrono::duration_cast<std::chrono::milliseconds>(
		           std::chrono::steady_clock::now() - save_start)
		    .count();
	};

	size_t               size = 0;
	vk::Result           result;
	std::vector<uint8_t> payload;
	for (uint32_t attempt = 0; attempt < 3; attempt++) {
		size   = 0;
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
		if (result != vk::Result::eSuccess || size == 0 ||
		    size > std::numeric_limits<uint32_t>::max()) {
			break;
		}
		payload.resize(size);
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
		if (result != vk::Result::eIncomplete) {
			break;
		}
	}
	if (result != vk::Result::eSuccess || size == 0 ||
	    size > std::numeric_limits<uint32_t>::max()) {
		PipelineCacheLog("Vulkan pipeline cache: save failed ({}, {:.2f} MB)",
		                 vk::to_string(result), static_cast<double>(size) / 1'000'000.0);
		return;
	}
	payload.resize(size);
	const auto get_ms       = elapsed_ms();
	auto       prefix       = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
	const auto payload_hash = XXH3_64bits(payload.data(), payload.size());
	if (payload_hash == m_saved_payload_hash) {
		// Pipelines that hit the driver cache do not change its data: skip rewriting an identical file.
		PipelineCacheLog("Vulkan pipeline cache: unchanged {:.2f} MB (get {} ms, total {} ms)",
		                 static_cast<double>(payload.size()) / 1'000'000.0, get_ms, elapsed_ms());
		return;
	}
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
		PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
		return;
	}
	auto temp_path = m_driver_cache_path;
	temp_path += ".tmp";
	Common::File file;
	uint32_t     prefix_written  = 0;
	uint32_t     payload_written = 0;
	if (file.Create(temp_path)) {
		file.Write(prefix.data(), static_cast<uint32_t>(prefix.size()), &prefix_written);
		file.Write(payload.data(), static_cast<uint32_t>(payload.size()), &payload_written);
	}
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	const bool written = prefix_written == prefix.size() && payload_written == payload.size() && flushed;
	if (!written || !DriverCachePolicy::ReplaceCacheFile(temp_path, m_driver_cache_path)) {
		PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
		                 Common::PathToString(m_driver_cache_path));
		return;
	}
	PipelineCacheLog("Vulkan pipeline cache: saved {:.2f} MB to {} (get {} ms, total {} ms)",
	                 static_cast<double>(payload.size()) / 1'000'000.0,
	                 Common::PathToString(m_driver_cache_path), get_ms, elapsed_ms());
	m_saved_payload_hash = payload_hash;
}

template <class Visit>
static bool ForEachPsTarget(const HW::Context& context, uint32_t colors, Visit visit);

void PipelineCache::GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state,
                                        bool single_sample, const AliasedColorTargets* aliased,
                                        bool may_defer_tess) {
	EXIT_NOT_IMPLEMENTED(command.GetUserConfig().HasUnsupportedStereoDrawState());
	WaitWarmUp();
	state.tess_deferred           = false;
	const auto& context           = command.GetRegisters();
	const auto& user_config       = command.GetUserConfig();
	const auto& sh                = context.GetShaderRegisters();
	const auto& vertex_regs       = command.GetShaders().GetVs();
	const auto& pixel_regs        = command.GetShaders().GetPs();
	auto&       vertex_info       = state.vertex_info;
	auto&       pixel_info        = state.ps_input_info;
	const bool  object_primitive_id = context.HasObjectPrimitiveIdOutput();
	// No color output is selected, merged or split into passes, so the pixel shader runs only for its
	// depth, discard or coverage effects (ResolveRenderColorTarget binds no target).
	const bool  color_disabled      = context.ColorWritesDisabled();
	const auto  write_mask          = color_disabled ? 0u : context.GetRenderTargetMask() & sh.m_cbShaderMask;
	uint32_t    color_output_mask   = 0;
	for (uint32_t index = 0; index < RENDER_COLOR_ATTACHMENTS_MAX; index++) {
		const auto slot = ShaderPixelExportTarget(sh.m_cbShaderMask, index);
		if (slot >= RENDER_COLOR_ATTACHMENTS_MAX) {
			break;
		}
		if (sh.target_output_mode[index] != 0 && render_target_mask_slot(write_mask, slot) != 0) {
			color_output_mask |= 1u << slot;
		}
	}
	const auto& db = sh.db_shader_control;
	const auto  stencil_export =
	    ResolveStencilExport(context, command.GetGraphics().stencil_export_enabled);
	if (db.shader_stencil_test_export_enable || db.shader_stencil_op_export_enable) [[unlikely]] {
		// One console line at each power of two, per kind.
		static std::atomic<uint32_t> s_asked {0}, s_exported {0};
		auto& counter = stencil_export != ShaderStencilExport::None ? s_exported : s_asked;
		if (const auto n = counter.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
			std::printf("Note: pixel shader stencil export %s (%u draws so far)\n",
			            &counter == &s_exported ? "passed to the host" : "kept on the registers", n);
		}
	}
	// Without color outputs, a pixel shader still runs for its depth or coverage side effects.
	const bool guest_pixel_active =
	    pixel_regs.ps_regs.data_addr != 0 &&
	    (color_output_mask != 0 || db.shader_kill_enable || db.shader_z_export_enable ||
	     db.shader_mask_export_enable || db.shader_dual_export_enable ||
	     stencil_export != ShaderStencilExport::None || db.shader_execute_on_noop ||
	     sh.AlphaToMask());
	const bool pixel_active = guest_pixel_active || object_primitive_id;
	if (object_primitive_id) {
		color_output_mask |= 1u << 7u;
	}
	state.ps_active = pixel_active;
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	const GraphicsCodeSnapshots native_code{};
	const auto& guest_code = state.guest_code ? *state.guest_code : native_code;
	std::array<ShaderParams, 3> vertex_params;
	if (tess_active) {
		// Guest geometry shaders run as host mesh shaders, which cannot follow tessellation.
		if ((context.GetShaderStages() & 0x20u) != 0) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(
				    "Warning: dropping tessellation draws with a geometry shader.\n");
			}
			return;
		}
		vertex_params = PrepareTessellationPrograms(vertex_regs, context, vertex_info);
	} else {
		vertex_params[0] = PrepareProgram(vertex_regs, context, user_config, vertex_info[0],guest_code.vertex,guest_code.geometry);
	}
	const bool mesh_active = vertex_info[0].logical_stage == ShaderType::Mesh;
	if (mesh_active && vertex_info[0].mesh.primitives_per_group == 0) {
		// shortcut: the shader does not run, so its buffer writes are lost too; run it with the
		// rasterizer off if a title needs them.
		static std::atomic<uint32_t> s_dropped {0};
		if (const auto n = s_dropped.fetch_add(1, std::memory_order_relaxed) + 1; std::has_single_bit(n)) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Warning: dropping draws of a geometry shader that emits no vertex, with any buffer "
			    "writes it makes (shader 0x{:016x}, {} draws so far).\n",
			    vertex_params[0].hash, n));
		}
		return;
	}
	if (object_primitive_id) {
		// PA_CL_OBJPRIM_ID_CNTL = 2: VGT_OBJECT_ID plus the pipelined 32-bit primitive ID.
		EXIT_NOT_IMPLEMENTED(sh.m_paClObjprimIdCntl != 2u || (sh.m_vgtDrawPayloadCntl & 8u) == 0 ||
		                     (!mesh_active && user_config.GetPrimType() != Prospero::PrimitiveType::kTriList));
		const auto& target = context.GetRenderTarget(7);
		EXIT_NOT_IMPLEMENTED(Prospero::ResolveRenderTargetFormat(target.info.format,
		                                                       target.info.channel_type)
		                         .buffer_format != Prospero::BufferFormat::k32UInt);
	}
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(!m_graphics.mesh_shader_enabled);
		auto& mesh              = vertex_info[0].mesh;
		mesh.output_primitive_id = object_primitive_id;
		mesh.host_subgroup_size = m_graphics.subgroup_size;
		const auto& limits      = m_graphics.mesh_shader_properties;
		const bool  layered      = ShaderRecompiler::IR::DecodePositionExportComponent(
		                               vertex_info[0].pa_cl_vs_out_cntl, 1, 2)
		                               .layer;
		mesh.layer_window =
		    layered && limits.maxMeshOutputLayers <
		                   m_graphics.GetPhysicalDeviceProperties().limits.maxFramebufferLayers
		        ? limits.maxMeshOutputLayers
		        : 0u;
		const auto  logical_threads =
		    mesh.threads_num[0] * mesh.threads_num[1] * mesh.threads_num[2];
		const auto host_threads = ((logical_threads + mesh.wave_size - 1u) / mesh.wave_size) *
		                          std::min(mesh.host_subgroup_size, mesh.wave_size);
		if (host_threads > limits.maxMeshWorkGroupInvocations ||
		    host_threads > limits.maxMeshWorkGroupSize[0] ||
		    mesh.max_vertices > limits.maxMeshOutputVertices ||
		    mesh.max_primitives > limits.maxMeshOutputPrimitives ||
		    mesh.lds_size_dwords * sizeof(uint32_t) > limits.maxMeshSharedMemorySize) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: dropping mesh draws the host does not support (shader 0x{:016x}).\n",
				    vertex_params[0].hash));
			}
			return;
		}
		// A task shader launches each record's groups and passes its draw parameters in a
		// payload beside the LDS, the allocation pair and the Layer array; without room for
		// it, or past the task launch limits, the CPU reads the records.
		if (state.indirect_count != 0 && m_graphics.task_shader_enabled &&
		    state.indirect_count <= std::min(limits.maxTaskWorkGroupCount[0],
		                                     limits.maxTaskWorkGroupTotalCount) &&
		    (mesh.lds_size_dwords + 2u + mesh.max_vertices +
		     ShaderRecompiler::IR::PushData::MeshTaskPayloadDwordCount) * sizeof(uint32_t) <=
		        limits.maxMeshPayloadAndSharedMemorySize) {
			vertex_info[0].indirect_offsets = state.indirect_offsets;
			vertex_info[0].indirect_draw    = true;
		}
	} else if (vertex_info[0].logical_stage == (tess_active ? ShaderType::Local : ShaderType::Vertex) &&
	           state.indirect_count != 0 && m_graphics.draw_parameters_enabled) {
		// GPU-read records: the vertex (or tessellation local) shader loads the patched user-data
		// slots from Vulkan's bases (KYTY_INDIRECT_DRAW_GPU, upstream a5b3673a), and its index
		// VGPRs start without the bases, also when the packet patches no slot: the hardware passes
		// the bases only through patched slots, and a fetch prolog adds the SGPRs the title set.
		vertex_info[0].indirect_offsets = state.indirect_offsets;
		vertex_info[0].indirect_draw    = true;
	}
	bool         mesh_layer_window = mesh_active && vertex_info[0].mesh.layer_window != 0;
	ShaderParams pixel_params;
	const uint32_t lookup_memo = DrawLookupMemoMode();
	const auto export_mapping = [&](const HW::ColorInfo& info) {
		const auto look_up = [&] {
			return TextureGetRenderTargetFormat(m_graphics, info.format, info.channel_type, info.channel_order)
			    .export_mapping;
		};
		const auto layout = static_cast<uint32_t>(info.format);
		const auto type   = static_cast<uint32_t>(info.channel_type);
		const auto order  = static_cast<uint32_t>(info.channel_order);
		if (lookup_memo == 0 || layout >= 64u || type >= 8u || order >= 4u) return look_up();
		auto& kept = m_export_mappings[(layout * 8u + type) * 4u + order];
		if (kept != 0 && lookup_memo == 1) return Prospero::ColorComponentMapping {static_cast<uint8_t>(kept)};
		const auto mapping = look_up();
		if (kept == 0) {
			PerfStats::Add(PerfStats::Counter::DlFormatMisses, 1);
		} else if (static_cast<uint8_t>(kept) != mapping.packed) {
			PerfStats::Add(PerfStats::Counter::DlDiffs, 1);
		}
		kept = static_cast<uint16_t>(0x100u | mapping.packed);
		return mapping;
	};
	if (pixel_active) {
		std::array<Prospero::ColorComponentMapping, RENDER_COLOR_ATTACHMENTS_MAX>
		    target_export_mapping {};
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			const auto& rt = context.GetRenderTarget(slot);
			if ((color_output_mask & (1u << slot)) != 0 && rt.Bound()) {
				target_export_mapping[slot] = export_mapping(rt.info);
			}
		}
		if (guest_pixel_active) {
			pixel_params = PrepareProgram(pixel_regs, sh, target_export_mapping, pixel_info, guest_code.pixel);
		} else {
			static constexpr std::array<uint32_t, 1> END_PROGRAM {0xbf810000u};
			pixel_info        = {}; // a reused draw state holds the pixel stage of an earlier draw
			pixel_params.code = END_PROGRAM;
			pixel_params.hash = XXH3_64bits(END_PROGRAM.data(), sizeof(END_PROGRAM));
		}
		pixel_info.object_primitive_id = object_primitive_id;
		pixel_info.mesh_layer_window   = mesh_layer_window;
		pixel_info.ps_stencil_export   = stencil_export;
		pixel_info.ps_early_z = pixel_info.ps_early_z && stencil_export == ShaderStencilExport::None;
		// Early and late tests only for draws that write neither depth nor stencil: killing shaders
		// that also wrote depth left square artifacts under that mode (cause not established).
		pixel_info.ps_pixel_sample_mask = context.GetExcludedSamples() != std::array<uint32_t, 2> {};
		if (pixel_info.ps_pixel_sample_mask) {
			// The rasterizer applies the mask before any test, so depth and stencil must follow it.
			// shortcut: a shader that also kills under DEPTH_BEFORE_SHADER then keeps the depth of the
			// pixels it kills; draw the depth apart when a title does that.
			pixel_info.ps_early_z = pixel_info.ps_early_late_z = false;
		}
		const auto& depth_control = context.GetDepthControl();
		pixel_info.ps_early_late_z = pixel_info.ps_early_late_z && m_graphics.early_and_late_fragment_tests_enabled &&
		                             !depth_control.z_write_enable && !depth_control.stencil_enable;
		if (pixel_info.ps_early_late_z) {
			static std::mutex                         early_late_mutex;
			static std::unordered_set<uint64_t>       early_late_logged;
			std::scoped_lock                          lock(early_late_mutex);
			if (early_late_logged.emplace(pixel_params.hash).second) {
				std::printf("Shader: pixel shader %016" PRIx64 " tests depth before and after\n", pixel_params.hash);
			}
		}
		// Disabled color (biased MODE=0) writes no export: the retained color registers are not validated.
		for (uint32_t export_index = 0; !color_disabled && export_index < 8u; export_index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, export_index);
			if (slot >= 8u || pixel_info.target_output_mode[export_index] == 0u) continue;
			const auto& rt = context.GetRenderTarget(slot);
			const auto target_mask = render_target_mask_slot(context.GetRenderTargetMask(), slot);
			if (!rt.Bound() || target_mask == 0u) continue;
			if (rt.info.channel_type == Prospero::ChannelType::kUInt) {
				pixel_info.target_uint_mask |= 1u << export_index;
			} else if (rt.info.channel_type == Prospero::ChannelType::kSInt) {
				pixel_info.target_sint_mask |= 1u << export_index;
			}
			const auto format = Prospero::ResolveRenderTargetFormat(rt.info.format, rt.info.channel_type);
			if (format.buffer_format != Prospero::BufferFormat::k11_11_10UNorm) continue;
			const auto mapping = pixel_info.target_export_mapping[export_index];
			const auto shader_mask = render_target_mask_slot(pixel_info.target_shader_mask, slot);
			// ONE * src + ZERO * dst writes the export unchanged, as with blending off.
			const auto& blend_control = context.GetBlendControl(slot);
			const bool  replace =
			    blend_control.color_srcblend == static_cast<uint8_t>(Prospero::BlendFactor::kOne) &&
			    blend_control.color_destblend == static_cast<uint8_t>(Prospero::BlendFactor::kZero) &&
			    blend_control.color_comb_fcn == static_cast<uint8_t>(Prospero::BlendOp::kAdd);
			const bool blend = blend_control.enable && !rt.info.blend_bypass && !replace;
			if (blend || (mapping.ApplyMask(target_mask) & 7u) != 7u ||
			    (mapping.ApplyMask(shader_mask) & 7u) != 7u ||
			    pixel_info.target_output_mode[export_index] != 9u) {
				EXIT("unsupported packed UNorm render-target export: slot=%u export=%u mode=%u "
				     "target_mask=0x%x shader_mask=0x%x mapping=0x%02x blend=%u\n",
				     slot, export_index, pixel_info.target_output_mode[export_index], target_mask,
				     shader_mask, mapping.packed, static_cast<uint32_t>(blend));
			}
			pixel_info.target_packed_unorm_mask |= 1u << export_index;
			pixel_info.target_round_mode |= static_cast<uint8_t>(rt.info.round_mode) << export_index;
		}
		pixel_info.ps_single_sample = single_sample;
		if (!mesh_active && !tess_active && Prospero::IsRectList(user_config.GetPrimType())) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::Rectangle;
		} else if (context.GetModeControl().provoking_vtx_last) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::LastVertex;
		} else {
			pixel_info.parameter_mode = ShaderPixelParameterMode::FirstVertex;
		}
		const auto& blend = context.GetBlendControl(0);
		pixel_info.dual_source_blending =
		    blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		    (BlendFactorIsDualSource(blend.color_srcblend) ||
		     BlendFactorIsDualSource(blend.color_destblend) ||
		     (blend.separate_alpha_blend && (BlendFactorIsDualSource(blend.alpha_srcblend) ||
		                                     BlendFactorIsDualSource(blend.alpha_destblend))));
		if (pixel_info.dual_source_blending) {
			// MRT1 supplies the second blend source for target 0; blended targets are not integer.
			pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
			pixel_info.target_export_mapping[1] = pixel_info.target_export_mapping[0];
			pixel_info.target_uint_mask &= ~2u;
			pixel_info.target_sint_mask &= ~2u;
		} else if (blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		           pixel_info.target_output_mode[0] != 0 && pixel_info.target_output_mode[0] != 7 &&
		           std::all_of(std::begin(pixel_info.target_output_mode) + 1,
		                       std::end(pixel_info.target_output_mode),
		                       [](uint8_t mode) { return mode == 0; })) {
			switch (ClassifyBlendMapping(blend, pixel_info.target_export_mapping[0])) {
				case BlendMappingSupport::SourceAlpha:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlpha;
					break;
				case BlendMappingSupport::SourceAlphaOne:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaOne;
					break;
				case BlendMappingSupport::SourceAlphaZero:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaZero;
					break;
				default: break;
			}
			if (pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				pixel_info.dual_source_blending     = true;
				pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
				pixel_info.target_export_mapping[1] = {};
			}
		}
		if (aliased != nullptr && aliased->Active()) {
			if (pixel_info.dual_source_blending || pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				EXIT("aliased color targets: E10 the draw already uses the second blend source\n");
			}
			std::array<uint8_t, 8> export_for_slot {};
			export_for_slot.fill(8);
			for (uint32_t index = 0; index < 8u; index++) {
				const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, index);
				if (slot < 8u) export_for_slot[slot] = static_cast<uint8_t>(index);
			}
			for (uint32_t index = 0; index < 8u; index++) {
				const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, index);
				if (slot >= 8u || aliased->component_mask[slot] == 0) continue;
				pixel_info.target_merge_slot[index] = export_for_slot[aliased->slot[slot]];
				pixel_info.target_merge_mask[index] = aliased->component_mask[slot];
			}
			pixel_info.target_merge_alpha_source = aliased->alpha_source;
			if (aliased->alpha_source) {
				pixel_info.dual_source_blending = true;
				if (pixel_info.target_merge_mask[1] == 0) {
					pixel_info.target_output_mode[1] = pixel_info.target_output_mode[0];
				}
			}
		}
	}
	vertex_info[0].pixel_input = mesh_active && pixel_active ? &pixel_info : nullptr;
	auto&       last_stage   = vertex_info[tess_active ? 2u : 0u];
	const auto& clip_control = context.GetClipControl();
	if (clip_control.clip_disable) {
		const auto& viewport = context.GetScreenViewport().viewports[0];
		const auto& limits   = m_graphics.GetPhysicalDeviceProperties().limits;
		auto&       clip     = last_stage.clip_space;
		clip.scale[0]        = viewport.xscale;
		clip.scale[1]        = viewport.yscale;
		clip.offset[0]       = viewport.xoffset;
		clip.offset[1]       = viewport.yoffset;
		clip.half_extent[0] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u)) * 0.5f;
		clip.half_extent[1] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u)) * 0.5f;
		clip.enabled = true;
	} else if (clip_control.user_clip_planes != 0) {
		// CLIP_DISABLE also disables user planes. How they combine with shader clip and cull
		// distances is unverified; draw push constants only reach VS/mesh and PS, and the
		// generated RECTLIST stages do not forward clip distances.
		// Draws whose plane setup is not emulated are drawn unclipped (extra geometry may show)
		// instead of aborting, as before user planes were emulated.
		const bool unsupported = (last_stage.pa_cl_vs_out_cntl & 0xffffu) != 0 || tess_active ||
		                         Prospero::IsRectList(user_config.GetPrimType()) ||
		                         clip_control.user_clip_plane_mode != 0 ||
		                         clip_control.user_clip_plane_negate_y ||
		                         clip_control.user_clip_plane_cull_only;
		if (!unsupported) {
			last_stage.user_clip_planes = clip_control.user_clip_planes;
		} else {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				LOGF("Warning: user clip planes not emulated for this draw; drawing unclipped "
				     "(UCP_ENA=0x%02x mode=%u negate_y=%d cull_only=%d tess=%d)\n",
				     static_cast<unsigned>(clip_control.user_clip_planes),
				     static_cast<unsigned>(clip_control.user_clip_plane_mode),
				     clip_control.user_clip_plane_negate_y ? 1 : 0,
				     clip_control.user_clip_plane_cull_only ? 1 : 0, tess_active ? 1 : 0);
			}
		}
	}
	// Draws the guest's layers in one pass where windows of maxMeshOutputLayers are not safe.
	const auto drop_layer_window = [&](std::atomic_bool* warned, const char* reason) {
		if (warned != nullptr && !warned->exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Warning: drawing a layered mesh shader {} in one pass; layers at or above "
			    "maxMeshOutputLayers are undefined (shader 0x{:016x}).\n",
			    reason, vertex_params[0].hash));
		}
		vertex_info[0].mesh.layer_window = 0;
		pixel_info.mesh_layer_window     = false;
		mesh_layer_window                = false;
	};
	// A sixth user clip plane takes the push-constant dword of the layer window.
	using ShaderRecompiler::IR::PushData;
	if (mesh_layer_window && PushData::UserClipPlaneDword + 4u * std::bit_width(last_stage.user_clip_planes) >
	                             PushData::MeshLayerBaseDword) {
		static std::atomic_bool warned = false;
		drop_layer_window(&warned, "with user clip plane 5");
	}
	auto push_data = ShaderRecompiler::IR::PushData::GraphicsWindow(
	    mesh_active, object_primitive_id, last_stage.user_clip_planes, mesh_layer_window);
	for (auto& stage: vertex_info) {
		stage.raw_parameter_mask = 0;
	}
	auto& cache = *m_program_cache;
	// KYTY_PS_EMIT_ASYNC: the async skip rules (ExecutePreparedDraw), before the targets are resolved:
	// a first lookup, no tessellation, no counting query, a vertex program that cannot write memory (known,
	// or with KYTY_VS_PRETRANSLATE new and scanned), color targets, and every target drawn in an earlier frame
	// (by registers). The pixel program must not write memory either (ProgramCache::Get). The vertex lookups
	// would need the pixel program's push data and inputs: a deferred draw stops here.
	const ProgramCache::PsDeferRules rules {.owner        = this,
	                                        .context      = &context,
	                                        .colors       = color_output_mask,
	                                        .vertex_stage = vertex_info[0].logical_stage,
	                                        .vertex_hash  = vertex_params[0].hash,
	                                        .frame        = Frame(),
	                                        .vertex_code  = vertex_params[0].code,
	                                        .vertex_scan  = m_async && ShaderPretranslate::VsEnabled() && !tess_active &&
	                                                       vertex_info[0].logical_stage == ShaderType::Vertex &&
	                                                       vertex_params[0].back_code.empty()};
	const bool counting = command.GetContext().GetOcclusionQueries().Counting();
	if (pixel_active) {
		const bool may_defer = may_defer_tess && m_ps_emit_async && !tess_active && !PerfStats::AbOff("ps_emit_async") &&
		                       !counting;
		cache.ps_defer    = may_defer ? &rules : nullptr;
		cache.ps_deferred = false;
		m_program_cache->Get(pixel_params, pixel_info, push_data);
		cache.ps_defer = nullptr;
		if (cache.ps_deferred) {
			// KYTY_VS_PRETRANSLATE: a new vertex code passed the rules above; its translation is queued now, so
			// that the draw is not skipped once more for it after the pixel emission.
			if (rules.vertex_scan && !cache.VertexCodeKnown(rules.vertex_stage, rules.vertex_hash)) {
				cache.vs_defer      = &rules;
				cache.tess_deferred = true; // only queues (TessPretranslatePeek)
				cache.tess_frame    = Frame();
				m_program_cache->Get(vertex_params[0], vertex_info[0], push_data);
				cache.vs_defer      = nullptr;
				cache.tess_deferred = false;
			}
			state.tess_deferred  = true;
			vertex_info[0].stage = {};
			PerfStats::Add(PerfStats::Counter::PsEmitDeferredDraws, 1);
			return;
		}
		for (const auto& output: pixel_info.stage.program->info.outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::ObjectPrimitiveId) {
				state.mrt_mask |= 1u << output.location;
			}
		}
		state.mrt_mask &= color_output_mask;
		// A slot merged into another attachment is still resolved, then folded into it.
		for (uint32_t index = 0; index < 8u; index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, index);
			if (slot < 8u && pixel_info.target_merge_mask[index] != 0) {
				state.mrt_mask |= color_output_mask & (1u << slot);
			}
		}
		// The last pre-rasterization stage writes the pixel shader's raw varyings as integers.
		last_stage.raw_parameter_mask = ShaderRecompiler::Spirv::PixelRawParameterMask(
		    pixel_info, pixel_info.stage.program->info.inputs);
	}
	// KYTY_TESS_PRETRANSLATE: with skipped tessellation draws (KYTY_ASYNC_TESS), the new LS, HS and DS
	// programs of a draw go to workers together and the draw is skipped; it then has no vertex program.
	// A draw whose pixel program (translated above) writes memory is not deferred, as the async rules
	// would not skip it. Aliased-target passes only lose colors, like any skipped draw. As for skipped pixel
	// emissions, every target (colors, written depth) must hold a render from an earlier frame: a target drawn
	// once (a bake, a probe) keeps its draw.
	// shortcut: only the untranslated LS/HS/DS writes are unknown, so a draw whose stages write is
	// skipped too until translated ("PERF tesspre writes" counts them); check them first if one does.
	cache.tess_defer    = may_defer_tess && tess_active && m_async_tess && ShaderPretranslate::TessEnabled() &&
	                      !command.GetContext().GetOcclusionQueries().Counting() &&
	                      !(pixel_active && pixel_info.stage.program != nullptr && StageWritesAnything(pixel_info.stage)) &&
	                      PsTargetsDrawnBefore(context, pixel_active ? color_output_mask : 0u, true);
	cache.tess_deferred = false;
	cache.tess_frame    = Frame();
	// KYTY_VS_PRETRANSLATE: a new vertex program of a draw with a pixel program that writes nothing may go to a
	// worker; the rest of the rules is checked at its miss (ProgramCache::VertexBlock).
	cache.vs_defer = may_defer_tess && rules.vertex_scan && pixel_active && !counting &&
	                         !StageWritesAnything(pixel_info.stage)
	                     ? &rules
	                     : nullptr;
	for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
		m_program_cache->Get(vertex_params[i], vertex_info[i], push_data);
	}
	cache.tess_defer = false;
	cache.vs_defer   = nullptr;
	// A window culls by the primitive's layer, so a program exporting none would draw in every window.
	// Each window also runs the mesh program again, which would repeat its writes to memory.
	if (mesh_layer_window && !cache.tess_deferred && vertex_info[0].stage.program != nullptr) {
		const auto& program = *vertex_info[0].stage.program;
		const bool  writes  = ShaderRecompiler::IR::WritesGuestMemory(program);
		const bool  exports_layer =
		    std::ranges::any_of(program.info.outputs, [](const auto& output) {
			    return output.kind == ShaderRecompiler::IR::StageOutputKind::Layer;
		    });
		// shortcut: a dropped draw looks its programs up twice each time and stores the unused windowed
		// ones; remember the answer per shader if this shows up in a profile.
		if (writes || !exports_layer) {
			static std::atomic_bool warned = false;
			drop_layer_window(exports_layer && writes ? &warned : nullptr, "that writes memory");
			push_data = PushData::GraphicsWindow(mesh_active, object_primitive_id,
			                                     last_stage.user_clip_planes);
			if (pixel_active) {
				m_program_cache->Get(pixel_params, pixel_info, push_data);
			}
			for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
				m_program_cache->Get(vertex_params[i], vertex_info[i], push_data);
			}
		}
	}
	if (cache.tess_deferred) {
		state.tess_deferred = true;
		vertex_info[0].stage = {};
		if (tess_active) PerfStats::Add(PerfStats::Counter::TessDeferredDraws, 1);
	} else if (may_defer_tess && (m_ps_emit_async || ShaderPretranslate::VsEnabled() ||
	                              (m_async_tess && ShaderPretranslate::TessEnabled()))) {
		// shortcut: a looked-up draw counts as drawn; draws dropped later (empty scissor, no target) are
		// rare. Async-skipped ones only skip into targets drawn in an earlier frame.
		const auto frame = Frame();
		ForEachPsTarget(context, pixel_active ? color_output_mask : 0u, [&](uint64_t key) {
			const bool repeats = lookup_memo != 0 && m_ps_target_notes.Repeats(key, frame);
			if (repeats && lookup_memo == 1) return;
			auto& history = m_ps_targets[key];
			if (repeats && (history.last_drawn != frame || history.first_drawn > frame)) {
				PerfStats::Add(PerfStats::Counter::DlDiffs, 1);
			} else if (lookup_memo != 0 && !repeats) {
				PerfStats::Add(PerfStats::Counter::DlTargetMisses, 1);
			}
			AsyncTargetNoteDrawn(history, frame);
		});
	}
}

// KYTY_PS_EMIT_ASYNC: calls `visit(key)` for the color targets of `colors` that have an address and for
// the depth target when depth or stencil is enabled. Keys pack the register address (40 bits), mip
// level, first slice, format and a depth bit. True when there is a color target.
template <class Visit>
static bool ForEachPsTarget(const HW::Context& context, uint32_t colors, Visit visit) {
	const auto key = [](uint64_t address, uint32_t level, uint32_t layer, uint32_t format, bool depth) {
		return (address & ((uint64_t {1} << 40) - 1)) | (uint64_t {level & 0xfu} << 40) |
		       (uint64_t {layer & 0xfffu} << 44) | (uint64_t {format & 0x7fu} << 56) | (uint64_t {depth} << 63);
	};
	bool color = false;
	for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
		const auto& rt = context.GetRenderTarget(slot);
		if ((colors & (1u << slot)) == 0 || !rt.Bound()) continue;
		color = true;
		visit(key(rt.base.addr, rt.view.current_mip_level, rt.view.base_array_slice_index,
		          static_cast<uint32_t>(rt.info.format), false));
	}
	const auto& control = context.GetDepthControl();
	const auto& depth   = context.GetDepthRenderTarget();
	const auto  address = depth.z_write_base_addr != 0 ? depth.z_write_base_addr : depth.stencil_write_base_addr;
	if ((control.z_write_enable || control.stencil_enable) && address != 0) {
		visit(key(address, depth.depth_view.current_mip_level, depth.depth_view.slice_start,
		          static_cast<uint32_t>(depth.z_info.format), true));
	}
	return color;
}

bool PipelineCache::PsTargetsDrawnBefore(const HW::Context& context, uint32_t colors, bool depth_only) const {
	const auto frame = Frame();
	bool       drawn = true;
	bool       any   = false;
	const bool color = ForEachPsTarget(context, colors, [&](uint64_t key) {
		const auto found = m_ps_targets.find(key);
		drawn = drawn && found != m_ps_targets.end() && AsyncTargetDrawnBefore(found->second, frame);
		any   = true;
	});
	return (depth_only ? any : color) && drawn;
}

ShaderProgram PipelineCache::GetComputeProgram(const HW::ComputeShaderInfo& regs,
                                               ShaderComputeInputInfo&      input_info,
                                               bool                         shader_data_buffer) {
	WaitWarmUp();
	input_info.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
	const auto        params      = PrepareProgram(regs, input_info);
	const auto&       limits      = m_graphics.GetPhysicalDeviceProperties().limits;
	// A wave64 group over the host invocation limit (1024 on AMD) runs two guest lanes per
	// invocation on 32-lane subgroups, which halves its invocations.
	const auto threads = input_info.threads_num[0] * input_info.threads_num[1] * input_info.threads_num[2];
	if (input_info.wave_size == 64u && threads > limits.maxComputeWorkGroupInvocations &&
	    m_graphics.compute_subgroup_size_control_enabled && m_graphics.min_subgroup_size <= 32u) {
		input_info.host_subgroup_size = 32u;
	}
	input_info.lds_storage = input_info.lds_size_dwords * 4u > limits.maxComputeSharedMemorySize;
	ShaderRecompiler::IR::PushData::Window push_data;
	if (shader_data_buffer) push_data.end = 0; // no room: a permutation of its own (module id)
	const auto        program          = m_program_cache->Get(params, input_info, push_data);
	// HW_ID2 reads are translated with the graphics compute queue's values.
	EXIT_NOT_IMPLEMENTED(program && input_info.async_compute && input_info.stage.program != nullptr &&
	                     input_info.stage.program->info.reads_queue_id);
	return program;
}

ShaderProgram PipelineCache::GetPreparedComputeProgram(const HW::ComputeShaderInfo& regs,ShaderComputeInputInfo& input,const ComputeCpuSnapshot& cpu) {
 WaitWarmUp();input.host_subgroup_size=m_graphics.SupportsComputeWave64() ? 64u : 32u;
 const auto params=PrepareProgram(regs,input,cpu.code);
 input.lds_storage=input.lds_size_dwords*4u>m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
 return m_program_cache->GetPreparedCompute(params,input,cpu);
}
bool PipelineStaticParameters::operator==(const PipelineStaticParameters& other) const noexcept {
	return std::memcmp(this, &other, sizeof(*this)) == 0;
}

// The key of a draw's pipeline. `predict`: a draw queued behind the current one, with predicted
// targets; returns false wherever the real lookup would stop the emulator, and logs nothing.
#define KYTY_KEY_CHECK(cond)                       \
	do {                                           \
		if (cond) {                                \
			if (predict) return false;             \
			EXIT_IF(cond);                         \
		}                                          \
	} while (false)
bool PipelineCache::MakeGraphicsKey(const HW::Context& ctx, const HW::UserConfig& ucfg,
                                    const DrawRenderState&           state,
                                    std::span<const RenderColorInfo> colors, bool depth_feedback,
                                    bool predict, GraphicsPipelineKey& key) const {
	key = {};
	const auto& depth          = state.depth_info;
	const auto  vertex_info    = state.VertexStages();
	const auto& ps_input_info  = state.ps_input_info;
	const auto& vs_input_info  = vertex_info.front();
	const auto* vertex_program = vs_input_info.stage.handle;
	const auto* pixel_program  = state.ps_input_info.stage.handle;

	KYTY_KEY_CHECK(vertex_program == nullptr);
	const bool ps_active = state.ps_active;
	KYTY_KEY_CHECK(ps_active && pixel_program == nullptr);
	KYTY_KEY_CHECK(colors.size() > RENDER_COLOR_ATTACHMENTS_MAX);
	const auto color_count = static_cast<uint32_t>(colors.size());


	const HW::ModeControl& mc = ctx.GetModeControl();

	const auto vs_id = vertex_program->id;
	const auto ps_id = ps_active ? pixel_program->id : 0;

	// Aliased targets were merged into one attachment when the pixel shader was selected.
	AliasedColorTargets aliased;
	uint32_t            aliased_targets = 0;
	std::array<uint8_t, 8> component_mask {};
	for (uint32_t index = 0; ps_active && index < 8u; index++) {
		const auto slot = ShaderPixelExportTarget(ps_input_info.target_shader_mask, index);
		if (slot < 8u && ps_input_info.target_merge_mask[index] != 0) {
			aliased_targets |= 1u << slot;
			component_mask[slot] = ps_input_info.target_merge_mask[index];
		}
	}
	if (aliased_targets != 0) {
		// A prediction skips aliased targets (merged when the pixel shader was selected).
		if (predict) return false;
		const auto reason = PlanAliasedColorTargets(m_graphics, ctx, aliased_targets, aliased);
		if (!reason.empty() ||
		    !std::equal(std::begin(aliased.component_mask), std::end(aliased.component_mask),
		                component_mask.begin()) ||
		    aliased.alpha_source != ps_input_info.target_merge_alpha_source) {
			if (predict) return false;
			EXIT("aliased color targets changed after shader selection:%s\n", reason.c_str());
		}
		if (aliased.alpha_source && color_count != 1) {
			if (predict) return false;
			EXIT("aliased color targets: E6 the second blend source needs a single attachment, "
			     "got %u\n",
			     color_count);
		}
	}

	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		key.vertex_shader_ids[i] = vertex_info[i].stage.handle->id;
	}
	key.ps_shader_id            = ps_id;
	auto& static_params         = key.static_params;
	auto& rendering             = key.rendering;
	uint32_t attachment_samples = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		const auto slot = colors[i].target_slot;
		KYTY_KEY_CHECK(slot >= RENDER_COLOR_ATTACHMENTS_MAX);
		rendering.color_count = std::max(rendering.color_count, slot + 1);
		KYTY_KEY_CHECK(!colors[i].image_id || colors[i].desc.view_info.format == vk::Format::eUndefined);
		const bool merged = aliased.component_mask[slot] != 0;
		static_params.color_mask[slot] = merged ? aliased.write_mask[slot] : colors[i].export_mapping.ApplyMask(render_target_mask_slot(ctx.GetRenderTargetMask(), slot));
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.color_mask[slot] = 1u;
		}
		rendering.color_formats[slot] = colors[i].desc.view_info.format;
		if (attachment_samples == 0) {
			attachment_samples = colors[i].desc.info.samples;
		} else if (attachment_samples != colors[i].desc.info.samples) {
			if (predict) return false;
			EXIT("mixed color attachment sample counts are unsupported: %u and %u\n",
			     attachment_samples, colors[i].desc.info.samples);
		}
		const auto& rt           = ctx.GetRenderTarget(colors[i].target_slot);
		const auto& bc           = merged ? aliased.blend[slot] : ctx.GetBlendControl(slot);
		auto        alpha_source = ShaderAlphaBlendSource::None;
		if (slot == 0 && ps_active) {
			alpha_source = ps_input_info.alpha_blend_source;
		}
		static_params.blend_enable[slot] = merged ? aliased.blend_enable[slot] : bc.enable && !rt.info.blend_bypass;
		// Packed 11_11_10 UNorm targets take only replace blends, which the shader export performs.
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.blend_enable[slot] = false;
		}
		if (static_params.blend_enable[slot] && !merged && alpha_source == ShaderAlphaBlendSource::None &&
		    ClassifyBlendMapping(bc, colors[i].export_mapping) != BlendMappingSupport::Direct) {
			static_params.blend_enable[slot] = false;
			static std::atomic_bool warned = false;
			if (!predict && !warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: blending disabled for unsupported color mapping "
				    "(slot={} mapping=0x{:02x} color={}/{} alpha={}/{} separate={}).\n",
				    slot, colors[i].export_mapping.packed, bc.color_srcblend, bc.color_destblend,
				    bc.alpha_srcblend, bc.alpha_destblend, bc.separate_alpha_blend ? 1 : 0));
			}
		}
		if (static_params.blend_enable[slot]) {
			auto blend = bc;
			switch (alpha_source) {
				case ShaderAlphaBlendSource::SourceAlpha:
					blend.color_srcblend  = RemapSourceAlphaFactor(blend.color_srcblend);
					blend.color_destblend = RemapSourceAlphaFactor(blend.color_destblend);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::SourceAlphaOne:
				case ShaderAlphaBlendSource::SourceAlphaZero:
					// The second source carries the mapped source factor; its alpha stays logical Sa.
					blend.color_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
					blend.color_destblend =
					    static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::None: break;
			}
			if (slot == 0 && aliased.alpha_source) {
				// The second source holds each component's owner alpha.
				blend.color_srcblend  = RemapSourceAlphaToSrc1Color(blend.color_srcblend);
				blend.color_destblend = RemapSourceAlphaToSrc1Color(blend.color_destblend);
				blend.alpha_srcblend  = RemapSourceAlphaToSrc1Color(blend.alpha_srcblend);
				blend.alpha_destblend = RemapSourceAlphaToSrc1Color(blend.alpha_destblend);
			}
			static_params.color_srcblend[slot]       = blend.color_srcblend;
			static_params.color_comb_fcn[slot]       = blend.color_comb_fcn;
			static_params.color_destblend[slot]      = blend.color_destblend;
			static_params.separate_alpha_blend[slot] = blend.separate_alpha_blend;
			if (blend.separate_alpha_blend) {
				static_params.alpha_srcblend[slot]  = blend.alpha_srcblend;
				static_params.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
				static_params.alpha_destblend[slot] = blend.alpha_destblend;
			}
		}
	}
	const bool with_depth =
	    depth.desc.view_info.format != vk::Format::eUndefined && static_cast<bool>(depth.image_id);
	if (with_depth) {
		const auto aspects       = depth.desc.view_info.aspect;
		rendering.depth_format   = aspects & vk::ImageAspectFlagBits::eDepth
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.stencil_format = aspects & vk::ImageAspectFlagBits::eStencil
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.depth_feedback = depth_feedback;
		if (attachment_samples == 0) {
			attachment_samples = depth.desc.info.samples;
		} else if (attachment_samples != depth.desc.info.samples) {
			if (predict) return false;
			EXIT("mixed color/depth sample counts are unsupported: %u and %u\n", attachment_samples,
			     depth.desc.info.samples);
		}
	}
	if (color_count == 0 && !with_depth) {
		attachment_samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
		KYTY_KEY_CHECK(!static_cast<bool>(
		    m_graphics.GetPhysicalDeviceProperties().limits.framebufferNoAttachmentsSampleCounts &
		    vulkan_sample_count(attachment_samples)));
	}
	KYTY_KEY_CHECK(attachment_samples == 0 ||
	        vulkan_sample_count(attachment_samples) == vk::SampleCountFlagBits {});

	constexpr uint32_t ExportsLayer = (1u << 18u) | (1u << 21u); // the index and the vector that holds it
	if ((vertex_info.back().pa_cl_vs_out_cntl & ExportsLayer) == ExportsLayer &&
	    (color_count != 0 || with_depth)) {
		// shortcut: an image with fewer layers than its view (logged by ClampLayersToBacking) keeps
		// the view's count here; key on the pass's count if a title ever does that.
		uint32_t layers = with_depth ? depth.desc.view_info.layer_count : UINT32_MAX;
		for (const auto& color: colors) layers = std::min(layers, color.desc.view_info.layer_count);
		static_params.layer_limit = static_cast<uint16_t>(layers);
	}

	if (!ps_active || ps_input_info.ps_pixel_sample_mask) {
		const auto excluded = ctx.GetExcludedSamples();
		for (size_t row = 0; row < excluded.size(); row++) static_params.excluded_samples[row] = excluded[row];
	}

	const auto& clip_control               = ctx.GetClipControl();
	static_params.negative_one_to_one      = !clip_control.dx_clip_space;
	static_params.depth_clip_enable        = clip_control.IsZClipEnabled();
	static_params.topology                 = state.topology;
	static_params.primitive_restart_enable = state.primitive_restart_enable;
	static_params.samples                  = attachment_samples;
	static_params.sample_shading_enable =
	    ps_active && attachment_samples > 1 && ps_input_info.ps_sample_shading;
	static_params.alpha_to_coverage_enable = ps_active && ctx.GetShaderRegisters().AlphaToMask();
	const bool rect_list = Prospero::IsRectList(ucfg.GetPrimType());
	// Without provokingVertexLast (MoltenVK) the host takes the first vertex for flat inputs it
	// interpolates; flat inputs the pixel shader reads per vertex still take the last one.
	static_params.provoking_vtx_last = mc.provoking_vtx_last && m_graphics.provoking_vertex_last_enabled;
	if (mc.provoking_vtx_last && !m_graphics.provoking_vertex_last_enabled) {
		static std::atomic_bool warned = false;
		if (!warned.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog(
			    "Warning: no last provoking vertex on this GPU: flat inputs use the first vertex.\n");
		}
	}
	static_params.polygon_mode =
	    ResolvePolygonMode(mc, !rect_list && mc.cull_front, !rect_list && mc.cull_back, m_graphics.fill_mode_non_solid_enabled);
	const bool mesh = vs_input_info.stage.program->stage == ShaderType::Mesh;
	if (vertex_info.size() == 3) {
		KYTY_KEY_CHECK(vs_input_info.tess.input_control_points == 0 ||
		        vs_input_info.tess.input_control_points > 32);
		static_params.patch_control_points =
		    static_cast<uint8_t>(vs_input_info.tess.input_control_points);
	} else if (!mesh && static_params.topology == vk::PrimitiveTopology::ePatchList) {
		// Rectangle lists expand through generated tessellation stages.
		static_params.patch_control_points = 3;
	}

	if (!mesh) {
		KYTY_KEY_CHECK(vs_input_info.buffers_num < 0 ||
		        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
		        vs_input_info.resources_num < 0 ||
		        vs_input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
		key.vertex_input.binding_count   = static_cast<uint8_t>(vs_input_info.buffers_num);
		key.vertex_input.attribute_count = static_cast<uint8_t>(vs_input_info.resources_num);
		for (int binding = 0; binding < vs_input_info.buffers_num; binding++) {
			const auto& buffer = vs_input_info.buffers[binding];
			key.vertex_input.bindings[binding] = {.stride   = buffer.stride,
			                                      .instance = buffer.fetch_index != 0};
		}
		for (int attribute = 0; attribute < vs_input_info.resources_num; attribute++) {
			const auto binding = vs_input_info.resources_dst[attribute].buffer_index;
			KYTY_KEY_CHECK(binding < 0 || binding >= vs_input_info.buffers_num);
			key.vertex_input.attributes[attribute] = {
			    .offset = static_cast<uint32_t>(vs_input_info.resources[attribute].Base48() -
			                                    vs_input_info.buffers[binding].addr),
			    .binding = static_cast<uint8_t>(binding),
			};
		}
	}
	return true;
}
#undef KYTY_KEY_CHECK

// shortcut: measurement only (KYTY_PERF_STATS=1), no behaviour change; remove once the
// SPI_PS_INPUT_CNTL DEFAULT_VAL rule is decided. For each new pipeline, counts the pixel inputs
// the hardware fills with DEFAULT_VAL (OFFSET bit 5 set, or no export at OFFSET in the last
// vertex stage) where we read something else: the VS parameter at OFFSET & 0x1f, or an
// unwritten location while DEFAULT_VAL is not 0,0,0,0.
static void CountPixelInputDefaults(const ShaderVertexInputInfo& last_stage,
                                    const ShaderPixelInputInfo&  pixel) {
	if (!PerfStats::Enabled() || last_stage.stage.program == nullptr ||
	    pixel.stage.program == nullptr || pixel.parameter_mode == ShaderPixelParameterMode::Rectangle) {
		return;
	}
	static std::atomic<uint64_t> pipelines {0}, hit_pipelines {0};
	const auto exports = last_stage.stage.program->param_export_mask;
	uint32_t read_vs = 0, read_unwritten = 0, custom = 0;
	for (uint32_t input = 0; input < pixel.input_num && input < 32u; input++) {
		const auto setting  = pixel.interpolator_settings[input];
		const bool exported = ((exports >> (setting & 0x1fu)) & 1u) != 0;
		if ((setting & 0x20u) == 0 && exported) continue;
		if (!exported && ((setting >> 8u) & 3u) == 0) continue;
		(exported ? read_vs : read_unwritten)++;
		custom += (pixel.custom_interpolation_mask >> input) & 1u;
	}
	const auto seen = ++pipelines;
	const auto hits = read_vs + read_unwritten != 0 ? ++hit_pipelines : hit_pipelines.load();
	if (read_vs + read_unwritten != 0) {
		std::printf("PERF arifix-s3 vs=0x%016" PRIx64 " ps=0x%016" PRIx64
		            " inputs=%u read_vs=%u read_unwritten=%u custom=%u exports=0x%08x\n",
		            last_stage.stage.program->shader_hash, pixel.stage.program->shader_hash,
		            read_vs + read_unwritten, read_vs, read_unwritten, custom, exports);
	}
	if (std::has_single_bit(seen)) {
		std::printf("PERF arifix-s3-seen pipelines=%" PRIu64 " hit_pipelines=%" PRIu64 "\n", seen,
		            hits);
	}
}

PipelineCache::Pipeline& PipelineCache::GetGraphicsPipeline(const CommandBuffer&   command,
                                                            const DrawRenderState& state,
                                                            std::span<const RenderColorInfo> colors,
                                                            bool depth_feedback) {
	WaitWarmUp();
	const auto  vertex_info    = state.VertexStages();
	const auto& ps_input_info  = state.ps_input_info;
	const auto& vs_input_info  = vertex_info.front();
	const auto* vertex_program = vs_input_info.stage.handle;
	const auto* pixel_program  = state.ps_input_info.stage.handle;
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);

	GraphicsPipelineKey key;
	(void)MakeGraphicsKey(command.GetRegisters(), command.GetUserConfig(), state, colors,
	                      depth_feedback, false, key);
	const bool  ps_active     = state.ps_active;
	const auto  vs_id         = vertex_program->id;
	const auto  ps_id         = key.ps_shader_id;
	const auto& rendering     = key.rendering;
	const auto& static_params = key.static_params;

	auto [iter, inserted] = m_graphics_pipelines.try_emplace(key);
	auto& pipeline        = iter->second;
	if (!inserted) {
		if (pipeline.store_id != 0 && m_store != nullptr) [[unlikely]] {
			m_store->NoteUsedPipeline(std::exchange(pipeline.store_id, 0));
		}
		return pipeline;
	}
	// KYTY_PIPELINE_PARALLEL: a worker may have it already; meanwhile the queued draws behind this
	// one get theirs started (the key is in the map now, so it is not handed out again).
	std::shared_ptr<PendingPipeline> pending;
	if (const auto found = m_pending.find(key); found != m_pending.end()) {
		pending = std::move(found->second);
		m_pending.erase(found);
	}
	if (m_pool != nullptr && m_prefetch_hook != nullptr && CpPipeline::IsBackThread()) {
		m_prefetch_hook(m_prefetch_context);
	}
	for (const auto& stage: vertex_info) {
		LoadStoredModule(stage.stage.module);
	}
	if (ps_active) {
		LoadStoredModule(ps_input_info.stage.module);
		CountPixelInputDefaults(vertex_info.back(), ps_input_info);
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(vs_input_info);
		if (ps_active) {
			ShaderDbgDumpInputInfo(ps_input_info);
		}
	}

	LogPipelineTrace("CreatePipelineInternal begin", vs_id, ps_id);
	const auto diag_begin = PerfStats::CompileLogEnabled() ? PerfStats::SteadyUs() : 0;
	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		PerfStats::ScopedTimer perf_timer(PerfStats::Counter::GfxPipelineNs,
		                                  PerfStats::Counter::GfxPipelineCount);
		const bool             back = CpPipeline::IsBackThread();
		PerfStats::ScopedTimer wait_timer(back ? PerfStats::Counter::GfxWaitBackNs : PerfStats::Counter::GfxWaitFrontNs,
		                                  back ? PerfStats::Counter::GfxWaitBack : PerfStats::Counter::GfxWaitFront);
		const Sync::ScopedHostStall host_stall;
		if (pending == nullptr && back && m_wait_scan && m_pool != nullptr && m_prefetch_hook != nullptr) {
			pending = CreateWhileScanning(key, state);
		}
		if (pending != nullptr) {
			TakePending(*pending);
			pipeline = pending->pipeline;
		} else {
			std::array<const ShaderModule*, 3> vertex_stages {};
			for (uint32_t i = 0; i < vertex_info.size(); i++) {
				vertex_stages[i] = vertex_info[i].stage.module;
			}
			CreatePipelineInternal(m_graphics, pipeline, rendering, key.vertex_input, static_params,
			                       std::span(vertex_stages).first(vertex_info.size()),
			                       ps_active ? ps_input_info.stage.module : nullptr, m_driver_cache);
		}
	}
	LogPipelineTrace("CreatePipelineInternal done", vs_id, ps_id);
	const auto feedback = pending != nullptr ? pending->feedback : LastPipelineCacheFeedback();
	if (PerfStats::CompileLogEnabled()) {
		// P time driver_hit(1/0, -1 unknown) us vs_id ps_id back(1: CP back thread, 0: GPU thread)
		//   (a pending one: us = the wait, W line)
		PerfStats::CompileLogLine("P %" PRIu64 " %d %" PRIu64 " %" PRIu64 " %" PRIu64 " %d", diag_begin,
		                          feedback.valid ? (feedback.hit ? 1 : 0) : -1,
		                          PerfStats::SteadyUs() - diag_begin, vs_id, ps_id,
		                          CpPipeline::IsBackThread() ? 1 : 0);
		if (pending != nullptr) {
			PerfStats::CompileLogLine("W %" PRIu64, diag_begin);
		}
		// K time hit <KeyText> [@record]: the whole key, to diff variants across launches; @record: the CP
		//   record index when the back thread creates it (F lines: the key predicted for that record).
		PerfStats::CompileLogLine("K %" PRIu64 " %d %s%s", diag_begin, feedback.valid ? (feedback.hit ? 1 : 0) : -1,
		                          KeyText(key).c_str(),
		                          CpPipeline::IsBackThread() ? fmt::format(" @{}", CpPipeline::Finished()).c_str() : "");
	}

	EXIT_NOT_IMPLEMENTED(pipeline.pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(pipeline.pipeline_layout == nullptr);
	if (auto* store = m_program_cache->store; store != nullptr) {
		store->AppendPipeline({.rendering     = rendering,
		                       .vertex_ids    = key.vertex_shader_ids,
		                       .ps_id         = key.ps_shader_id,
		                       .vertex_input  = key.vertex_input,
		                       .static_params = static_params});
	}
	CheckpointDriverCache(feedback);

	return pipeline;
}

std::string PipelineCache::KeyText(const GraphicsPipelineKey& key) {
	const auto& rendering = key.rendering;
	std::string line      = fmt::format("{:x} {:x} {:x} {:x} | {}", key.vertex_shader_ids[0], key.vertex_shader_ids[1],
	                                    key.vertex_shader_ids[2], key.ps_shader_id, rendering.color_count);
	for (const auto format: rendering.color_formats) line += fmt::format(",{}", static_cast<int>(format));
	line += fmt::format(" {} {} {} |", static_cast<int>(rendering.depth_format),
	                    static_cast<int>(rendering.stencil_format), rendering.depth_feedback ? 1 : 0);
	const auto& vi = key.vertex_input;
	for (uint32_t i = 0; i < vi.binding_count; i++) {
		line += fmt::format(" {}:{}", vi.bindings[i].stride, vi.bindings[i].instance ? 1 : 0);
	}
	line += " /";
	for (uint32_t i = 0; i < vi.attribute_count; i++) {
		line += fmt::format(" {}:{}", vi.attributes[i].offset, vi.attributes[i].binding);
	}
	line += " | ";
	const auto* sp = reinterpret_cast<const uint8_t*>(&key.static_params);
	for (size_t i = 0; i < sizeof(key.static_params); i++) line += fmt::format("{:02x}", sp[i]);
	line += fmt::format(" | {:x}", GraphicsPipelineKeyHash {}(key));
	return line;
}

void PipelineCache::Prefetch(const HW::Context& ctx, const HW::UserConfig& ucfg,
                             const DrawRenderState& state, std::span<const RenderColorInfo> colors,
                             bool blocking, uint64_t record) {
	GraphicsPipelineKey key;
	if (m_pool == nullptr || !MakeGraphicsKey(ctx, ucfg, state, colors, false, true, key)) {
		PerfStats::Add(PerfStats::Counter::PrefetchNoKey, 1);
		if (PerfStats::CompileLogEnabled()) [[unlikely]] {
			PerfStats::CompileLogLine("F %" PRIu64 " %" PRIu64 " nokey", PerfStats::SteadyUs(), record);
		}
		return;
	}
	blocking           = blocking && m_blocking_first;
	const auto pending = m_pending.find(key);
	const bool known   = pending != m_pending.end() || m_graphics_pipelines.contains(key);
	if (PerfStats::CompileLogEnabled()) [[unlikely]] {
		// F time record known(1/0, 2: new and blocking) <KeyText>: the key predicted for a queued draw (K lines:
		//   the real one).
		PerfStats::CompileLogLine("F %" PRIu64 " %" PRIu64 " %d %s", PerfStats::SteadyUs(), record,
		                          known ? 1 : blocking ? 2 : 0,
		                          KeyText(key).c_str());
	}
	if (known) {
		PerfStats::Add(PerfStats::Counter::PrefetchKnown, 1);
		if (blocking && pending != m_pending.end() && !pending->second->blocking &&
		    pending->second->state.load(std::memory_order_acquire) == 0) {
			// Queued for a draw that could be skipped; this one will wait for it.
			pending->second->blocking = true;
			std::scoped_lock lock(m_pool->mutex);
			m_pool->blocking.push_back(pending->second);
			m_pool->work.notify_one();
		}
		return;
	}
	PerfStats::Add(PerfStats::Counter::PrefetchStarted, 1);
	StartPending(key, state, false, blocking);
}

PipelineCache::Pipeline* PipelineCache::FindGraphicsPipeline(const CommandBuffer&   command,
                                                             const DrawRenderState& state,
                                                             std::span<const RenderColorInfo> colors,
                                                             bool depth_feedback) {
	WaitWarmUp();
	GraphicsPipelineKey key;
	(void)MakeGraphicsKey(command.GetRegisters(), command.GetUserConfig(), state, colors,
	                      depth_feedback, false, key);
	const auto found = m_graphics_pipelines.find(key);
	if (found == m_graphics_pipelines.end()) {
		return nullptr;
	}
	if (found->second.store_id != 0 && m_store != nullptr) [[unlikely]] {
		m_store->NoteUsedPipeline(std::exchange(found->second.store_id, 0));
	}
	return &found->second;
}

bool PipelineCache::SkipMissing(const CommandBuffer& command, const DrawRenderState& state,
                                std::span<const RenderColorInfo> colors, bool depth_feedback) {
	GraphicsPipelineKey key;
	(void)MakeGraphicsKey(command.GetRegisters(), command.GetUserConfig(), state, colors,
	                      depth_feedback, false, key);
	PendingPipeline* job = nullptr;
	if (const auto pending = m_pending.find(key); pending != m_pending.end()) {
		job = pending->second.get();
		if (job->state.load(std::memory_order_acquire) == 2) {
			return false;
		}
		if (job->first_skip == ASYNC_PIPELINE_NOT_SKIPPED && !job->skip_miss) {
			// A predicted key now skipped: its turn comes in first-skip order, not after the predictions.
			std::scoped_lock lock(m_pool->mutex);
			if (job->state.load(std::memory_order_relaxed) == 0) {
				m_pool->AddSkipped(pending->second);
			}
		}
	} else {
		job = StartPending(key, state, true);
		if (job == nullptr) {
			return false;
		}
		if (m_prefetch_hook != nullptr && CpPipeline::IsBackThread()) {
			m_prefetch_hook(m_prefetch_context);
		}
	}
	// Past the cap the draw waits; a job still queued is then created inline (TakePending). One a
	// worker is creating stays skipped: waiting would block the CP for the rest of its creation,
	// and the hole lasts at most one creation longer.
	const bool may_skip =
	    AsyncPipelineMaySkip(job->first_skip, Frame(), AsyncUncapped(*job));
	job->last_skip.store(Frame(), std::memory_order_relaxed);
	job->overdue.store(Frame() - job->first_skip >= ASYNC_PIPELINE_SKIP_FRAMES, std::memory_order_relaxed);
	if (PerfStats::CompileLogEnabled()) [[unlikely]] {
		LogSkip(*job, may_skip);
	}
	if (!may_skip && job->state.load(std::memory_order_acquire) == 0 &&
	    (!m_blocking_first || AsyncPipelineWaitAtCap(m_cap_wait_frame, Frame()))) {
		PerfStats::Add(PerfStats::Counter::AsyncBlockCap, 1);
		return false;
	}
	return true;
}

PipelineCache::PendingPipeline* PipelineCache::StartPending(const GraphicsPipelineKey& key,
                                                            const DrawRenderState&     state,
                                                            bool first, bool blocking) {
	auto       job         = std::make_shared<PendingPipeline>();
	const auto vertex_info = state.VertexStages();
	job->key               = key;
	job->stage_count       = static_cast<uint32_t>(vertex_info.size());
	for (uint32_t i = 0; i < job->stage_count; i++) {
		job->stages[i] = vertex_info[i].stage.module;
		if (job->stages[i] == nullptr) return nullptr;
	}
	job->pixel = state.ps_active ? state.ps_input_info.stage.module : nullptr;
	if (state.ps_active && job->pixel == nullptr) return nullptr;
	auto* started = job.get();
	job->skip_miss = first;
	job->blocking  = blocking;
	m_pending.emplace(key, job);
	{
		std::scoped_lock lock(m_pool->mutex);
		if (first) {
			m_pool->AddSkipped(std::move(job));
		} else {
			(blocking ? m_pool->blocking : m_pool->queue).push_back(std::move(job));
			m_pool->prefetched++;
			m_pool->work.notify_one();
		}
	}
	return started;
}

void PipelineCache::LogSkip(PendingPipeline& job, bool may_skip) {
	const auto frame = Frame();
	const auto age   = frame - job.first_skip;
	const bool first = job.log_frame == ASYNC_PIPELINE_NOT_SKIPPED;
	if (!first && (frame == job.log_frame || (may_skip && age % 5 != 0))) return;
	job.log_frame = frame;
	int64_t pos   = -1;
	size_t  len   = 0;
	{
		std::scoped_lock lock(m_pool->mutex);
		// Position in the workers' order (AsyncPipelinePop): the blocking keys (a skipped one is not looked for
		// there), the skipped keys by turn, then the predicted queue.
		const auto& skipped = m_pool->skipped;
		const auto& queue   = m_pool->queue;
		int64_t ahead       = static_cast<int64_t>(m_pool->blocking.size());
		len                 = m_pool->blocking.size() + skipped.size() + queue.size();
		for (uint32_t pass = 0; pass < 5 && pos < 0; pass++) {
			for (const auto& queued: pass < 4 ? skipped : queue) {
				if (pass < 4 && AsyncTurn(*queued) != pass) continue;
				if (queued.get() == &job) {
					pos = ahead;
					break;
				}
				ahead++;
			}
		}
	}
	// A (first skip) / Q (every 5 guest frames) / X (past the cap, once a frame): time key_hash
	//   age_frames queue_pos(-1: not queued) queue_len state skip_miss
	PerfStats::CompileLogLine("%c %" PRIu64 " %zx %" PRIu64 " %" PRId64 " %zu %u %d",
	                          !may_skip ? 'X' : first ? 'A' : 'Q', PerfStats::SteadyUs(),
	                          GraphicsPipelineKeyHash {}(job.key), age, pos, len,
	                          job.state.load(std::memory_order_acquire), job.skip_miss ? 1 : 0);
}

bool PipelineCache::AsyncUncapped(const PendingPipeline& job) const {
	return m_async_tess && job.stage_count == 3;
}

uint32_t PipelineCache::AsyncTurn(const PendingPipeline& job) const {
	const bool uncapped = AsyncUncapped(job);
	if (!m_shown_first) return uncapped ? 1 : 0;
	return AsyncPipelineTurn(uncapped, job.overdue.load(std::memory_order_relaxed),
	                         job.last_skip.load(std::memory_order_relaxed), Frame());
}

void PipelineCache::ProbeSkipped() {
	SetPipelineCreationQuiet(true);
	auto&            pool = *m_pool;
	std::unique_lock lock(pool.mutex);
	for (;;) {
		pool.probe_work.wait(lock, [&pool] { return pool.stop || !pool.probes.empty(); });
		if (pool.stop) return;
		auto job = std::move(pool.probes.front());
		pool.probes.pop_front();
		uint32_t queued = 0;
		if (!job->state.compare_exchange_strong(queued, 1)) continue; // taken inline or by a worker
		pool.probing++;
		lock.unlock();
		bool created = false;
		{
			PerfStats::ScopedTimer timer(PerfStats::Counter::AsyncProbeNs, PerfStats::Counter::AsyncProbes);
			created = CreatePending(*job, true, true);
		}
		PerfStats::Add(PerfStats::Counter::AsyncProbeHits, created ? 1 : 0);
		lock.lock();
		pool.probing--;
		job->state.store(created ? 2 : 0, std::memory_order_release);
		if (!created) {
			// A worker that popped a predicted key meanwhile dropped it: queued again here.
			pool.skipped.push_back(std::move(job));
			pool.work.notify_one();
		}
		pool.done.notify_all();
	}
}

bool PipelineCache::CreatePending(PendingPipeline& job, bool worker, bool cached_only) {
	for (uint32_t i = 0; i < job.stage_count; i++) {
		LoadStoredModule(job.stages[i]);
	}
	LoadStoredModule(job.pixel);
	const auto begin = PerfStats::CompileLogEnabled() ? PerfStats::SteadyUs() : 0;
	const bool created =
	    CreatePipelineInternal(m_graphics, job.pipeline, job.key.rendering, job.key.vertex_input,
	                           job.key.static_params, std::span(job.stages).first(job.stage_count),
	                           job.pixel, m_driver_cache, cached_only);
	if (!created) return false;
	job.feedback = LastPipelineCacheFeedback();
	EXIT_NOT_IMPLEMENTED(job.pipeline.pipeline == nullptr || job.pipeline.pipeline_layout == nullptr);
	if (PerfStats::CompileLogEnabled()) {
		// J time driver_hit us vs_id ps_id worker(1/0) skip_miss(1/0) key_hash: a pipeline handed out
		// ahead of its draw.
		PerfStats::CompileLogLine("J %" PRIu64 " %d %" PRIu64 " %" PRIu64 " %" PRIu64 " %d %d %zx", begin,
		                          job.feedback.valid ? (job.feedback.hit ? 1 : 0) : -1,
		                          PerfStats::SteadyUs() - begin, job.key.vertex_shader_ids[0],
		                          job.key.ps_shader_id, worker ? 1 : 0, job.skip_miss ? 1 : 0,
		                          GraphicsPipelineKeyHash {}(job.key));
	}
	return true;
}

void PipelineCache::TakePending(PendingPipeline& job) {
	uint32_t state = 0;
	if (!job.state.compare_exchange_strong(state, 1)) {
		if (state == 2) {
			m_pool->ready++;
			return;
		}
		std::unique_lock lock(m_pool->mutex);
		m_pool->done.wait(lock, [&job] { return job.state.load(std::memory_order_acquire) != 1; });
		state = 0;
		if (!job.state.compare_exchange_strong(state, 1)) {
			m_pool->waited++;
			return;
		}
		// A probe that found nothing: created here, not behind the queue.
	}
	m_pool->taken++;
	CreatePending(job, false);
	job.state.store(2, std::memory_order_release);
}

std::shared_ptr<PipelineCache::PendingPipeline> PipelineCache::CreateWhileScanning(const GraphicsPipelineKey& key,
                                                                                  const DrawRenderState&     state) {
	auto       job         = std::make_shared<PendingPipeline>();
	const auto vertex_info = state.VertexStages();
	job->key               = key;
	job->stage_count       = static_cast<uint32_t>(vertex_info.size());
	for (uint32_t i = 0; i < job->stage_count; i++) {
		job->stages[i] = vertex_info[i].stage.module;
		if (job->stages[i] == nullptr) return nullptr;
	}
	job->pixel = state.ps_active ? state.ps_input_info.stage.module : nullptr;
	if (state.ps_active && job->pixel == nullptr) return nullptr;
	const auto workers = m_pool->threads.size();
	{
		std::scoped_lock lock(m_pool->mutex);
		if (m_pool->running >= workers) {
			// Every worker busy (with queued draws' pipelines): no wait, no scan; create it here.
			job->state.store(1, std::memory_order_relaxed);
		} else {
			m_pool->blocking.push_front(job);
		}
	}
	if (job->state.load(std::memory_order_relaxed) == 1) {
		CreatePending(*job, false);
		job->state.store(2, std::memory_order_release);
		return job;
	}
	m_pool->work.notify_one();
	for (;;) {
		// Records the front published while this one is created (each one looked at once).
		m_prefetch_hook(m_prefetch_context);
		std::unique_lock lock(m_pool->mutex);
		if (m_pool->done.wait_for(lock, std::chrono::milliseconds(2),
		                          [&job] { return job->state.load(std::memory_order_acquire) == 2; })) {
			break;
		}
		uint32_t queued = 0;
		if (m_pool->running >= workers && job->state.compare_exchange_strong(queued, 1)) {
			// Still queued behind busy workers: create it here (the workers skip a taken job).
			lock.unlock();
			CreatePending(*job, false);
			job->state.store(2, std::memory_order_release);
			break;
		}
	}
	return job;
}

PipelineCache::Pipeline& PipelineCache::GetComputePipeline(const ShaderComputeInputInfo& input_info) {
	WaitWarmUp();
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);

	const auto& compute_program = input_info.stage.module->handle;

	auto& pipelines       = input_info.dispatch_base ? m_compute_base_pipelines : m_compute_pipelines;
	auto [iter, inserted] = pipelines.try_emplace(compute_program.id);
	auto& pipeline        = iter->second;
	if (!inserted) {
		return pipeline;
	}
	LoadStoredModule(input_info.stage.module);

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(input_info);
	}

	const auto diag_begin = PerfStats::CompileLogEnabled() ? PerfStats::SteadyUs() : 0;
	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		PerfStats::ScopedTimer perf_timer(PerfStats::Counter::CsPipelineNs,
		                                  PerfStats::Counter::CsPipelineCount);
		const Sync::ScopedHostStall host_stall;
		CreatePipelineInternal(m_graphics, pipeline, *input_info.stage.module, m_driver_cache,
		                       input_info.dispatch_base);
	}
	if (PerfStats::CompileLogEnabled()) {
		const auto feedback = LastPipelineCacheFeedback();
		PerfStats::CompileLogLine("C %" PRIu64 " %d %" PRIu64 " %" PRIu64, diag_begin,
		                          feedback.valid ? (feedback.hit ? 1 : 0) : -1,
		                          PerfStats::SteadyUs() - diag_begin, compute_program.id);
	}

	EXIT_NOT_IMPLEMENTED(pipeline.pipeline == nullptr);
	EXIT_NOT_IMPLEMENTED(pipeline.pipeline_layout == nullptr);
	CheckpointDriverCache(LastPipelineCacheFeedback());

	return pipeline;
}
#include "graphics/host_gpu/renderer/pipeline/guestComputePreparation.inc.h"

} // namespace Libs::Graphics
