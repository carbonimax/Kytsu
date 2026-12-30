#include <stdexcept>
#include "common/assert.h"
#include "common/guestMemory.h"
#include "graphics/shader/shaderCompiler.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "gpu_blit_shaders/gpu_dispatch_threads_spv.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/gpuMarkers.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/dispatchChainPolicy.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {
// KYTY_PERF_STATS=1: counts dispatches whose program starts with s_endpgm (they are still recorded).
static void NoteEmptyProgram(uint64_t code_addr) {
	if (PerfStats::Enabled() && (*reinterpret_cast<const uint32_t*>(code_addr) & 0xFFFF0000u) == 0xBF810000u) {
		PerfStats::Add(PerfStats::Counter::EmptyDispatches, 1);
	}
}

static bool FillSourcesDisjoint(std::span<const ShaderRecompiler::IR::DescriptorValue> sources,
                                 GuestRange destination, uint32_t output_buffer = UINT32_MAX) {
	for (uint32_t i = 0; i < sources.size(); ++i) {
		if (i == output_buffer) continue;
		const auto source = DecodeNativeDescriptor<ShaderBufferResource>(sources[i]);
		const auto bytes  = source.GetSize();
		if (source.Base48() < destination.End() && destination.address < source.Base48() + bytes)
			return false;
	}
	return true;
}

bool RenderExecutor::TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
                                                const CommandBuffer&          buffer) {
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) {
		EXIT("compute runtime buffer count does not match shader metadata\n");
	}
	// A whole-surface clear needs no XOR-swizzled tile addresses. Image, address, run-time
	// descriptor (DMA) and GDS accesses reach memory the buffer checks below never see: consuming
	// such a dispatch would drop them.
	if (program.info.has_bitwise_xor || program.has_address_writes ||
	    std::ranges::any_of(program.info.images, [](const auto& image) { return image.written; }) ||
	    std::ranges::none_of(program.info.buffers, [](const auto& resource) { return resource.written; })) {
		return false;
	}
	auto& cache = buffer.GetContext().GetTextureCache();
	// Once per reason: a dispatch writing metadata that these checks (new with official PR #1803)
	// now run instead of consuming as a clear.
	const auto note_kept = [&](std::atomic_bool& noted, const char* reason) {
		if (noted.load(std::memory_order_relaxed)) {
			return;
		}
		for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
			const auto address = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]).Base48();
			if (program.info.buffers[i].written && address != 0 && cache.IsMeta(address) &&
			    !noted.exchange(true)) {
				std::printf("Warning: compute dispatch writing HTile metadata at 0x%016" PRIx64
				            " runs instead of a metadata clear (%s)\n",
				            address, reason);
				return;
			}
		}
	};
	if (program.info.uses_dma || program.info.uses_gds) {
		static std::atomic_bool noted {false};
		note_kept(noted, "DMA or GDS access");
		return false;
	}
	// A clear reads at most a few constants (the clear value, the surface layout). A larger or
	// unbounded read is data being copied, e.g. onto HTile memory a game freed and reused.
	constexpr uint64_t MaxClearConstantsBytes = 4096;
	Common::SmallVector<TextureCache::MetaClearTarget, 8> targets;
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource   = program.info.buffers[i];
		const auto  descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		const auto  address    = descriptor.Base48();
		if (address == 0) {
			continue; // an unbound slot reaches no memory
		}
		// Metadata that is also read is not proven to be fully overwritten.
		if (resource.written && resource.read) {
			return false;
		}
		if (!resource.written && resource.read &&
		    (descriptor.NumRecords() == UINT32_MAX || descriptor.GetSize() > MaxClearConstantsBytes)) {
			static std::atomic_bool noted {false};
			note_kept(noted, "reads more than 4 KiB");
			return false;
		}
		targets.push_back({address, descriptor.GetSize(), resource.written});
	}
	// Only write-only metadata becomes a clear, and writes to other memory must still happen: the
	// texture cache checks every target and marks the surfaces under one lock, all or none.
	return cache.ClearMetaSurfaces({targets.begin(), targets.size()});
}

bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                              uint32_t group_y, uint32_t group_z, uint32_t mode,
                              ShaderBufferResource& resolved_descriptor, uint32_t& resolved_clear,
                              uint64_t& resolved_size) {
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	if (fill.kind != ShaderRecompiler::IR::UniformFillKind::Buffer) {
		return false;
	}
	const auto element_size = fill.words * sizeof(uint32_t);
	const auto descriptor =
	    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
	constexpr std::array formats {
	    Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k32_32UInt,
	    Prospero::BufferFormat::k32_32_32UInt, Prospero::BufferFormat::k32_32_32_32UInt};
	// Offset-or-swizzle bounds do not describe the element range proved by the shader.
	if (descriptor.Stride() != element_size || descriptor.Format() != formats[fill.words - 1] ||
	    descriptor.SwizzleEnabled() || descriptor.IndexStride() != 0 || descriptor.AddTid() ||
	    descriptor.OutOfBounds() == 3 || descriptor.Base48() == 0) {
		return false;
	}
	if (input.threads_num[0] == 0 || input.threads_num[0] != fill.group_stride[0] ||
	    input.threads_num[1] != 1 || input.threads_num[2] != 1 || group_x == 0 || group_y != 1 ||
	    group_z != 1 || mode != (input.dispatch_thread_dimensions ? 0x61u : 0x41u)) {
		return false;
	}
	const uint64_t invocations = input.dispatch_thread_dimensions
	                                 ? group_x
	                                 : static_cast<uint64_t>(group_x) * input.threads_num[0];
	const auto     size        = descriptor.GetSize();
	const auto elements = descriptor.NumRecords();
	// Invocations whose element index reaches the bound do not store.
	const bool covered = fill.bounded_elements != 0
	                         ? std::min<uint64_t>(invocations, fill.bounded_elements) == elements
	                         : invocations == elements;
	if (!covered || invocations > uint64_t {UINT32_MAX} + 1 || size == 0 || size > UINT32_MAX ||
	    (input.dispatch_thread_dimensions &&
	     (group_x % input.threads_num[0] != 0 || input.dispatch_threads_num[0] != group_x ||
	      input.dispatch_threads_num[1] != 1 || input.dispatch_threads_num[2] != 1))) {
		return false;
	}
	if (!FillSourcesDisjoint(resources.buffers, {descriptor.Base48(), size}, fill.resource))
		return false;
	resolved_descriptor = descriptor;
	resolved_clear      = fill.value;
	resolved_size       = size;
	return true;
}

bool RenderExecutor::TryConsumeComputeFill(const ShaderComputeInputInfo& input,
                                          CommandBuffer& command, uint32_t group_x,
                                          uint32_t group_y, uint32_t group_z, uint32_t mode) {
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	auto&       cache     = command.GetContext().GetTextureCache();
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Image) {
		if (mode != 0x41u || input.dispatch_thread_dimensions || fill.value > 255 ||
		    input.threads_num[2] != 1)
			return false;
		const auto  descriptor = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[0]);
		const auto& resource   = program.info.images[0];
		if (descriptor.IsNull() || descriptor.Format() != Prospero::BufferFormat::k8UInt ||
		    descriptor.Type() != Prospero::ImageType::kColor2DArray || descriptor.MetaCompress() ||
		    descriptor.WriteCompress() || descriptor.BaseLevel() > descriptor.LastLevel() ||
		    descriptor.BaseLevel() > descriptor.MaxMip() ||
		    descriptor.BaseArray5() > descriptor.Depth() || descriptor.DstSelX() != 4)
			return false;
		const std::array extents {
		    std::max(1u, (descriptor.Width5() + 1u) >> descriptor.BaseLevel()),
		    std::max(1u, (descriptor.Height5() + 1u) >> descriptor.BaseLevel()),
		    descriptor.Depth() - descriptor.BaseArray5() + 1u};
		const std::array groups {group_x, group_y, group_z};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const uint64_t threads = input.threads_num[axis];
			// Guest image writes outside the descriptor dimensions are discarded. Only the
			// final workgroup may extend beyond the selected image view.
			if (threads == 0 || threads != fill.group_stride[axis] ||
			    groups[axis] != (extents[axis] + threads - 1) / threads ||
			    groups[axis] * threads > UINT32_MAX) return false;
		}
		const auto  binding     = ResolveTexture(resource, resources.images[0]);
		const auto& destination = binding.desc.info.data;
		if (!binding.image_id || !FillSourcesDisjoint(resources.buffers, destination)) return false;
		std::scoped_lock lock {cache.m_lock};
		const auto&      image = cache.GetImage(binding.image_id);
		const auto&      view  = binding.desc.view_info;
		if (image.backing.format != vk::Format::eD32SfloatS8Uint || image.info.samples != 1 ||
		    image.info.stencil != destination || view.base_level >= image.backing.mip_levels ||
		    view.base_layer >= image.backing.layers || view.layer_count != extents[2] ||
		    view.layer_count > image.backing.layers - view.base_layer ||
		    std::max(1u, image.info.extent.width >> view.base_level) != extents[0] ||
		    std::max(1u, image.info.extent.height >> view.base_level) != extents[1]) return false;
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eStencil, view.base_level,
		                                       1, view.base_layer, view.layer_count};
		vk::ClearValue clear {};
		clear.depthStencil = vk::ClearDepthStencilValue {0.0f, fill.value};
		cache.ClearImage(command, binding.image_id, image.backing.format, range, clear);
		return true;
	}
	ShaderBufferResource descriptor;
	uint32_t             packed_clear = 0;
	uint64_t             size         = 0;
	if (!ResolveComputeBufferFill(input, group_x, group_y, group_z, mode, descriptor, packed_clear,
	                              size)) {
		return false;
	}
	bool       idle = false;
	const bool image_clear =
	    cache.ClearImageFromBuffer(command, descriptor.Base48(), size, packed_clear, &idle);
	if (image_clear) {
		// shortcut: memory a target in use shares with another owner inside one frame keeps its old
		// bytes. Drop the idle test if a title needs them: some titles clear 150 MB of targets a frame.
		if (idle && m_context.IsMapped(descriptor.Base48(), size)) {
			m_context.GetBufferCache().FillClearedImage(descriptor.Base48(), size, packed_clear);
		}
	} else {
		// CPU fills invalidate overlapping cached images. Preserve the native dispatch for
		// partial or ambiguous image backings, including pooled metadata aliases.
		if ((descriptor.Base48() & 3u) != 0 ||
		    !m_context.IsMapped(descriptor.Base48(), size) ||
		    cache.IsRegionRegistered(descriptor.Base48(), size)) {
			return false;
		}
		// Metadata need not have an image backing yet. Keep proven fills in guest memory
		// when CPU-owned, so color-clear discovery can read them without a GPU download.
		m_context.GetBufferCache().FillBuffer(descriptor.Base48(), size, packed_clear, false);
	}
	static std::atomic<uint32_t> logged_clears {0};
	if (logged_clears.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("GraphicsRenderDispatchDirect: compute %s shader=0x%016" PRIx64
		     " addr=0x%016" PRIx64 " size=0x%016" PRIx64 " value=0x%08" PRIx32 "\n",
		     image_clear ? "image clear" : "buffer fill", input.stage.program->shader_hash,
		     descriptor.Base48(), size, packed_clear);
	}
	return true;
}

// Global loads read pages without a buffer as zero. Cache the 32 KiB after each base the shader
// takes from user data or scalar loads before the dispatch reads it.
static void CacheDmaBases(RenderContext& context, const ShaderStageRuntime& stage) {
	const auto back = [&context](uint32_t low, uint32_t high) {
		const auto base = low | uint64_t {high} << 32u;
		for (uint64_t index = 0; index <= 2; ++index) {
			const auto page = base + index * BufferCache::CACHING_PAGESIZE;
			if (context.IsMapped(page, 1)) context.GetBufferCache().FindBdaBuffer(page, 1);
		}
	};
	const auto& info = stage.program->info;
	const auto& flat = stage.resources->flattened_srt;
	const auto& user = stage.resources->user_data;
	for (const auto [low, high]: info.address_bases) back(flat[low], flat[high]);
	// KYTY_USER_ADDRESS_BASES: off by default on Apple, a suspect in a macOS slowdown (PR #143).
	static std::atomic<int64_t> user_bases_once {Common::OnceUnset};
	const auto user_bases = static_cast<bool>(Common::Once(user_bases_once, [] {
		const char* value = std::getenv("KYTY_USER_ADDRESS_BASES");
#if defined(__APPLE__)
		return value != nullptr && value[0] != '0';
#else
		return value == nullptr || value[0] != '0';
#endif
	}));
	if (!user_bases) return;
	for (const auto [low, high]: info.user_address_bases) back(user[low], user[high]);
}

// Recognized traversals trace the mirror of the TLAS whose header address the shader loads from
// scalar data.
static void PrepareRayQuery(RenderContext& context, const ShaderStageRuntime& stage,
                            PreparedBindings& bindings) {
	const auto& program = *stage.program;
	const auto  dword   = program.bindings.ray_query_dword;
	if (dword == ShaderRecompiler::IR::PushData::NoStart) return;
	const auto& flat       = stage.resources->flattened_srt;
	const auto [low, high] = program.info.ray_query_tlas;
	const auto address = context.GetRayTracing()->Prepare(flat[low] | uint64_t {flat[high]} << 32u);
	bindings.shader_data[dword]     = static_cast<uint32_t>(address);
	bindings.shader_data[dword + 1] = static_cast<uint32_t>(address >> 32u);
}

static void BindSharedMemory(RenderContext& context, ShaderComputeInputInfo& input,
                             PreparedBindings& bindings, uint64_t indirect_args = 0) {
	if (input.stage.program->bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& cache = context.GetBufferCache();
	if (indirect_args != 0) {
		// KYTY_FEX_FIXTURE_ALIAS_READ: the counts below are read through the guest address, with no admission.
		if (Common::GuestMemory::AliasReadFixture()) {
			LibKernel::Memory::AliasReadRefuseTerminal(LibKernel::Memory::AliasReadRefusal::RawReadGpuDirty, "dispatch_shared_memory", indirect_args, sizeof(input.workgroup_counts));
		}
		cache.ReadMemory(indirect_args, sizeof(vk::DispatchIndirectCommand));
		std::memcpy(input.workgroup_counts, reinterpret_cast<const void*>(indirect_args),
		            sizeof(input.workgroup_counts));
	}
	// LDS has no contents to preserve between dispatches. The existing shader hazard
	// barriers also order other users of this GPU-only utility buffer.
	auto& storage = cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	uint64_t size = sizeof(uint32_t);
	if (std::ranges::find(input.workgroup_counts, 0u) == std::end(input.workgroup_counts)) {
		size = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
		EXIT_IF(size == 0 || size > limit);
		for (const auto count: input.workgroup_counts) {
			EXIT_IF(size > limit / count);
			size *= count;
		}
	}
	bindings.shared_memory = {storage.Handle(), 0, size};
}

int DispatchChainMode() {
	static const int mode = [] {
		const char* env   = std::getenv("KYTY_DISPATCH_CHAIN");
		int         value = 1;
		if (env != nullptr && env[0] != '\0') {
			value = std::atoi(env);
		}
		if (value < 0 || value > 2) {
			value = 0;
		}
		std::printf("Dispatch chain: mode %d\n", value);
		return value;
	}();
	return mode;
}

namespace DispatchChain {

enum class Counter : uint32_t {
	Direct,       // direct dispatches recorded
	DirectWrites, // of which write memory (the previous behavior's hazard barrier)
	Indirect,     // indirect dispatches (never chained)
	Chained,      // no barrier before the dispatch inside a chain
	Hazard,       // hazard barriers (ALL_COMMANDS -> COMPUTE)
	Order,        // COMPUTE -> COMPUTE barriers
	Flush,        // deferred trailing barriers (COMPUTE -> ALL_COMMANDS)
	Fresh,        // dispatches starting a chain
	Epoch,        // ordered: guest sync point
	Conflict,     // ordered: RAW, WAR or WAW on a host range
	Unknown,      // ordered: address, GDS or image heap accesses
	Cap,          // ordered: tracking cap
	HazardReason, // hazard inside a chain (first writer)
	Alias,        // of the conflicts: guest memory only (different host resources)
	Missed,       // verification: guest overlap left without a barrier
	Count
};

namespace {

std::array<std::atomic<uint64_t>, static_cast<size_t>(Counter::Count)> g_counters {};

// Writes after reads need only the execution dependency; writes become visible to later reads
// and writes of the next dispatches.
void ComputeOrderBarrier(vk::CommandBuffer vk_buffer) {
	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                        vk::AccessFlagBits::eUniformRead;
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                          vk::PipelineStageFlagBits::eComputeShader, vk::DependencyFlags {}, 1,
	                          &barrier, 0, nullptr, 0, nullptr);
}

uint64_t HandleKey(vk::Buffer buffer) noexcept {
	return reinterpret_cast<uint64_t>(static_cast<VkBuffer>(buffer));
}

// What a direct dispatch reads and writes, from its final bindings: host buffer ranges and images,
// and the guest address ranges behind them (an image and a buffer can cover the same guest memory).
// Accesses that the bindings do not describe make the dispatch unknown. With guest != nullptr the
// guest ranges also go there (verification).
void CollectAccesses(RenderContext& context, const ShaderComputeInputInfo& input,
                     const PreparedBindings& bindings, bool writes, Accesses& host,
                     std::vector<Access>* guest) {
	using ShaderRecompiler::IR::DescriptorBindingKind;
	const auto& program = *input.stage.program;
	const auto& counts  = program.bindings.descriptor_counts;
	host.Clear();
	host.writes  = writes;
	host.unknown = program.has_address_writes || program.info.uses_dma ||
	               program.info.uses_image_heap || program.info.uses_gds ||
	               bindings.gds.buffer != nullptr ||
	               counts[static_cast<size_t>(DescriptorBindingKind::Gds)] != 0 ||
	               counts[static_cast<size_t>(DescriptorBindingKind::BdaPagetable)] != 0 ||
	               counts[static_cast<size_t>(DescriptorBindingKind::FaultBuffer)] != 0;
	if (guest != nullptr) {
		guest->clear();
	}
	for (const auto& resource: program.info.buffers) {
		const auto index = resource.descriptor_index;
		if (index == UINT32_MAX || index >= bindings.buffers.size() ||
		    index >= bindings.buffer_sources.size()) {
			continue;
		}
		const auto& source = bindings.buffer_sources[index];
		if (source.size == 0) {
			continue; // null binding: no access reaches memory
		}
		const auto& view = bindings.buffers[index];
		if (!view.buffer) {
			// Null descriptor (KYTY_BOUNDS_MODE device path, binding under one dword): the device
			// reads zero and drops writes, so no access reaches memory. Its handle key would also be
			// GuestMemory.
			continue;
		}
		const auto  end  = view.range == VK_WHOLE_SIZE ? UINT64_MAX : view.offset + view.range;
		host.ranges.push_back({HandleKey(view.buffer), view.offset, end, resource.written});
		const Access memory {GuestMemory, source.address, source.address + source.size, resource.written};
		host.ranges.push_back(memory);
		if (guest != nullptr) {
			guest->push_back(memory);
		}
	}
	for (uint32_t i = 0; i < program.info.images.size() && i < bindings.images.size(); i++) {
		const auto id = bindings.images[i].image_id;
		if (!id) {
			continue;
		}
		const bool write = program.info.images[i].written;
		host.ranges.push_back({ImageKey(id.index), 0, UINT64_MAX, write});
		const auto& info = context.GetTextureCache().GetImage(id).info;
		for (const auto range: {info.data, info.stencil}) {
			if (range.size != 0) {
				const Access memory {GuestMemory, range.address, range.address + range.size, write};
				host.ranges.push_back(memory);
				if (guest != nullptr) {
					guest->push_back(memory);
				}
			}
		}
	}
	if (bindings.shared_memory.buffer != nullptr) {
		// LDS backing: one utility buffer range that every such dispatch rewrites.
		const auto&  view = bindings.shared_memory;
		const Access access {HandleKey(view.buffer), view.offset, view.offset + view.range, true};
		host.ranges.push_back(access);
		if (guest != nullptr) {
			guest->push_back(access);
		}
	}
}

} // namespace

void Add(Counter counter, uint64_t value = 1) noexcept {
	g_counters[static_cast<size_t>(counter)].fetch_add(value, std::memory_order_relaxed);
}

void Report(double seconds, uint64_t frames) {
	if (DispatchChainMode() != 2) {
		return;
	}
	std::array<uint64_t, static_cast<size_t>(Counter::Count)> v {};
	for (size_t i = 0; i < v.size(); i++) {
		v[i] = g_counters[i].exchange(0, std::memory_order_relaxed);
	}
	const auto n = [&](Counter c) { return v[static_cast<size_t>(c)]; };
	std::printf("PERF dchain %.1fs: frames=%" PRIu64 " direct=%" PRIu64 " writers=%" PRIu64
	            " indirect=%" PRIu64 " before=%" PRIu64 " after=%" PRIu64 " hazard=%" PRIu64
	            " order=%" PRIu64 " flush=%" PRIu64 " chained=%" PRIu64 " fresh=%" PRIu64
	            " epoch=%" PRIu64 " conflict=%" PRIu64 " unknown=%" PRIu64 " cap=%" PRIu64
	            " hazard_in_chain=%" PRIu64 " alias=%" PRIu64 " missed=%" PRIu64 "\n",
	            seconds, frames, n(Counter::Direct), n(Counter::DirectWrites), n(Counter::Indirect),
	            n(Counter::DirectWrites) + n(Counter::Direct),
	            n(Counter::Hazard) + n(Counter::Order) + n(Counter::Flush), n(Counter::Hazard),
	            n(Counter::Order), n(Counter::Flush), n(Counter::Chained), n(Counter::Fresh),
	            n(Counter::Epoch), n(Counter::Conflict), n(Counter::Unknown), n(Counter::Cap),
	            n(Counter::HazardReason), n(Counter::Alias), n(Counter::Missed));
}

} // namespace DispatchChain

void CommandBuffer::FlushDispatchChain() const {
	EXIT_IF(!m_dispatch_chain.pending || IsInvalid());
	m_dispatch_chain.Reset();
	// The trailing barrier of the chain, as each dispatch recorded it before chaining.
	ShaderAccessBarrier(m_buffer, vk::PipelineStageFlagBits::eComputeShader);
	if (DispatchChainMode() == 2) {
		DispatchChain::Add(DispatchChain::Counter::Flush);
	}
}

// Records the barrier a direct dispatch of a chain needs before it and updates the chain.
// KYTY_MEM_IMPORT_SHADERS: the listed compute shader's bindings leave imported memory.
struct ImportShaderScope {
	ImportShaderScope(BufferCache& c, uint64_t cs_address): cache(c) { cache.BeginImportShader(cs_address); }
	~ImportShaderScope() { cache.EndImportShader(); }
	ImportShaderScope(const ImportShaderScope&)            = delete;
	ImportShaderScope& operator=(const ImportShaderScope&) = delete;
	BufferCache&       cache;
};

static void ChainDispatchBarrier(RenderContext& context, const CommandBuffer& buffer,
                                 vk::CommandBuffer vk_buffer, const ShaderComputeInputInfo& input,
                                 const PreparedBindings& bindings, bool writes,
                                 DispatchChain::Accesses& accesses,
                                 std::vector<DispatchChain::Access>& guest) {
	using namespace DispatchChain;
	const bool verify = DispatchChainMode() == 2;
	CollectAccesses(context, input, bindings, writes, accesses, verify ? &guest : nullptr);
	auto&      state    = buffer.DispatchChainState();
	const auto epoch    = GuestSyncEpoch();
	const auto decision = Decide(state, accesses, epoch);
	const bool skip_verify = ImageSkipVerify::Enabled();
	if (skip_verify) [[unlikely]] {
		// The image barriers Image::Transit left to the chain while this dispatch committed its bindings.
		auto& pending = ImageSkipVerify::PendingChainSkips();
		for (const auto& skip: pending) {
			SkippedImage checked {0, skip.generation, skip.buffer, skip.covered, skip.older};
			for (const auto& binding: bindings.images) {
				if (binding.image_id && &context.GetTextureCache().GetImage(binding.image_id) == skip.image) {
					checked.key = ImageKey(binding.image_id.index);
					break;
				}
			}
			const auto fault = CheckSkippedImage(state, checked, accesses,
			                                     reinterpret_cast<uint64_t>(static_cast<VkCommandBuffer>(vk_buffer)),
			                                     decision.barrier);
			ImageSkipVerify::NoteChainCheck(static_cast<uint8_t>(fault), *skip.image, input.stage.program->shader_hash);
		}
		pending.clear();
	}
	if (verify) {
		Add(Counter::Direct);
		if (writes) {
			Add(Counter::DirectWrites);
		}
		constexpr std::array reasons {Counter::Chained,  Counter::Fresh,   Counter::Epoch,
		                              Counter::Conflict, Counter::Unknown, Counter::Cap,
		                              Counter::HazardReason};
		Add(reasons[static_cast<size_t>(decision.reason)]);
		if (decision.reason == Reason::Conflict) {
			// Same check on the host ranges alone: a guest-only overlap is an image and a buffer
			// (or two images) over the same guest memory.
			const auto host_only = [](const Access& a) { return a.resource != GuestMemory; };
			bool host_conflict = false;
			for (const auto& a: accesses.ranges) {
				for (const auto& b: state.window) {
					host_conflict |= host_only(a) && host_only(b) && Overlaps(a, b);
				}
			}
			if (!host_conflict) {
				Add(Counter::Alias);
			}
		}
		if (decision.barrier == Barrier::None && state.pending) {
			// Independent check on guest addresses: a dispatch left unordered after another one
			// must not touch guest memory that the other writes, nor write what it reads.
			for (const auto& a: guest) {
				const auto hit = std::find_if(state.guest_window.begin(), state.guest_window.end(),
				                              [&](const Access& b) { return Overlaps(a, b); });
				if (hit != state.guest_window.end()) {
					Add(Counter::Missed);
					static std::atomic<uint32_t> logged {0};
					if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
						std::printf("PERF dchain missed: shader=0x%016" PRIx64 " range=0x%" PRIx64
						            "-0x%" PRIx64 "%s against 0x%" PRIx64 "-0x%" PRIx64 "%s\n",
						            input.stage.program->shader_hash, a.begin, a.end,
						            a.write ? " w" : " r", hit->begin, hit->end,
						            hit->write ? " w" : " r");
					}
					break;
				}
			}
		}
	}
	if (decision.barrier == Barrier::Hazard) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	} else if (decision.barrier == Barrier::ComputeToCompute) {
		ComputeOrderBarrier(vk_buffer);
	}
	if (verify) {
		if (decision.barrier == Barrier::Hazard) {
			Add(Counter::Hazard);
		} else if (decision.barrier == Barrier::ComputeToCompute) {
			Add(Counter::Order);
		}
		if (!state.pending || decision.barrier != Barrier::None) {
			state.guest_window.clear();
		}
		state.guest_window.insert(state.guest_window.end(), guest.begin(), guest.end());
	}
	Commit(state, accesses, epoch, decision.barrier);
	if (skip_verify) [[unlikely]] {
		NoteChainImages(state, accesses);
	}
}

void RenderExecutor::PublishGuestComputeResources(LibKernel::Memory::DirectGpuResourceBatch& owner,std::span<const GuestComputeWrite> writes,bool dispatch,bool allow_mirror,const GuestComputePairResources* deferred_release,GuestRange borrowed,ImageId mip_image,uint32_t mip_level) {
 using namespace LibKernel::Memory;
 constexpr bool batch_enabled = Common::GuestMemory::FexBuild; // frozen at its validated value
 constexpr bool keep_image = false; // frozen at its validated value
 const bool finishing_borrow=!borrowed.Empty();
 if(finishing_borrow && !m_context.RecordRetainedGuestImage(borrowed))
  throw std::runtime_error("GUEST_COMPUTE_REFUSED missing_retained_image");
 const auto finish_release=[&] {
  if(!deferred_release) return;
  deferred_release->label64_write.Store64(*deferred_release->deferred_label);
  deferred_release=nullptr;
 };
 uint64_t remaining=64*1024*1024;
 const bool batch=dispatch && batch_enabled && !writes.empty() && std::ranges::all_of(writes,[&](const auto& write) {
  if(write.size>remaining) return false;
  remaining-=write.size;
  if(!write.dcc_keys && !write.image) return true;
  const auto canonical=owner.CanonicalAddress(write.address,write.size);
  if(!canonical) return false;
  if(write.dcc_keys) {
   // The batch records all image copies before changing any keys in the guest backing.
   return std::ranges::none_of(writes,[&](const auto& other) {
    if(&other==&write) return false;
    const auto address=owner.CanonicalAddress(other.address,other.size);
    return !address || (canonical<address+other.size && address<canonical+write.size);
   });
  }
  return m_context.GetTextureCache().CanBatchGuestComputeDownload(canonical,write.size);
 });
 if(!batch) {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchPublishInitialRetireNs,PerfStats::t_profile_guest_dispatch_scope);
  if(owner.WaitGpuRetired()!=DirectCpuStatus::Ready) throw std::runtime_error("GUEST_COMPUTE_REFUSED dispatch_fence");
  if(finishing_borrow) m_context.CompleteRetainedGuestImage();
 }
 const auto publish_dcc_keys=[&](const GuestComputeWrite& write,bool needs_retirement) {
  std::vector<uint8_t> keys(write.size);
  if(owner.CopyBacking(write.address,keys)!=DirectCpuStatus::Ready) throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=dcc_keys_read");
  if(TextureCache::GuestDccUncompressed(keys)) return false;
  std::fill(keys.begin(),keys.end(),uint8_t{0xff});
  if((needs_retirement && owner.WaitGpuRetired()!=DirectCpuStatus::Ready) || owner.PublishRetiredBacking(write.address,keys)!=DirectCpuStatus::Ready)
   throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=dcc_keys_publication");
  return true;
 };
 struct PendingPublication {
  GuestComputeWrite write;
  uint64_t canonical;
  GuestRange publication;
  std::unique_ptr<Buffer> buffer;
 };
 std::vector<PendingPublication> pending;
 std::optional<size_t> reusable_readback;
 // Keep all staging memory alive through the real fence, including when recording a later copy throws.
 const auto retire=[&](void*) { if(owner.WaitGpuRetired()!=DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=batch_readback_fence\n"); };
 std::unique_ptr<void,decltype(retire)> fence(nullptr,retire);
 const bool trace=PerfStats::t_profile_guest_dispatch_scope && PerfStats::GuestComputeFlowEnabled();
 std::vector<GuestComputeWrite> published;
 for(const auto& write:writes) {
  const auto canonical=owner.CanonicalAddress(write.address,write.size);if(!canonical) throw std::runtime_error("GUEST_COMPUTE_REFUSED publication_not_admitted");
  if(std::any_of(published.begin(),published.end(),[&](const auto& previous){return previous.address==canonical && previous.size==write.size && previous.image==write.image && previous.dcc_keys==write.dcc_keys;})) continue;
  bool did_publish=!batch;
  if(batch) {
   auto& entry=pending.emplace_back(PendingPublication{write,canonical,{write.address,write.size},nullptr});
   if(!fence) fence.reset(&owner);
   if(!write.dcc_keys) {
    auto flags=vk::BufferUsageFlags(vk::BufferUsageFlagBits::eTransferDst);
    if(write.image) flags|=vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
    if(!reusable_readback) {
     if(m_guest_compute_readback && m_guest_compute_readback->Size()>=write.size) {
      if(PerfStats::t_profile_guest_dispatch_scope) PerfStats::Add(PerfStats::Counter::GuestDispatchReusedReadbackBuffers,1);
     } else {
      const auto reuse_flags=vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
      m_guest_compute_readback=std::make_unique<Buffer>(m_context.GetGraphics(),m_context.GetCommandScheduler(),MemoryUsage::Download,0,reuse_flags,write.size);
     }
     entry.buffer=std::move(m_guest_compute_readback);
     reusable_readback=pending.size()-1;
    } else {
     entry.buffer=std::make_unique<Buffer>(m_context.GetGraphics(),m_context.GetCommandScheduler(),MemoryUsage::Download,0,flags,write.size);
    }
    if(write.image) entry.publication=m_context.GetTextureCache().RecordGuestComputeDownload(canonical,write.size,write.address,owner,*entry.buffer,mip_image,mip_level);
    else m_context.GetBufferCache().RecordGuestComputeDownload(canonical,write.size,*entry.buffer,owner.ReadbackCpuAccess(write.address,write.size));
   }
  }
  else if(write.dcc_keys) did_publish=publish_dcc_keys(write,true);
  else if(write.image) m_context.GetTextureCache().DownloadGuestCompute(canonical,write.size,write.address,owner);
  else m_context.GetBufferCache().DownloadGuestCompute(canonical,write.size,write.address,owner);
  published.push_back({canonical,write.size,write.image,write.dcc_keys});
  if(did_publish) {
   if(trace) owner.TraceComputeFlow('W',write.address,write.size,write.dcc_keys ? 2u : unsigned(write.image));
   finish_release();
  }
 }
 fence.reset();
 if(batch && finishing_borrow) m_context.CompleteRetainedGuestImage();
 size_t dcc_checks=0,dcc_updates=0;
 for(const auto& [write,canonical,publication,result]:pending) {
  if(write.dcc_keys) {
   EXIT_IF(result);
   ++dcc_checks;
   if(publish_dcc_keys(write,false)) {
    ++dcc_updates;
    if(trace) owner.TraceComputeFlow('W',write.address,write.size,2u);
   }
   continue;
  }
  const auto offset=publication.address-write.address;
  result->Invalidate(offset,publication.size);
  if(owner.PublishRetiredBacking(publication.address,result->Mapped().subspan(offset,publication.size))!=DirectCpuStatus::Ready)
   throw std::runtime_error("GUEST_COMPUTE_REFUSED phase=batch_readback_publication");
  if(write.image) m_context.GetTextureCache().CompleteGuestComputeDownload(canonical,write.size);
  if(trace) owner.TraceComputeFlow('W',publication.address,publication.size,unsigned(write.image));
  finish_release();
 }
 // The bound image has already lost its DCC descriptor, so keep those publications out of the mirror.
 if(allow_mirror && keep_image && dcc_checks==0) {
  for(auto it=pending.rbegin();it!=pending.rend();++it) {
   if(it->write.image && it->publication.size==it->write.size &&
      m_context.GetTextureCache().KeepGuestComputeImage(it->canonical,it->write.size,it->buffer)) break;
  }
 }
 // A retained image owns its postimage until the backing comparison.
 if(reusable_readback) m_guest_compute_readback=std::move(pending[*reusable_readback].buffer);
 if(batch && PerfStats::t_profile_guest_dispatch_scope) {
  PerfStats::Add(PerfStats::Counter::GuestDispatchBatchedReadbackCopies,pending.size()-dcc_checks);
  PerfStats::Add(PerfStats::Counter::GuestDispatchBatchedDccChecks,dcc_checks);
  PerfStats::Add(PerfStats::Counter::GuestDispatchBatchedDccUpdates,dcc_updates);
 }
 if(PerfStats::t_profile_guest_dispatch_scope && !published.empty() &&
    std::none_of(published.begin(),published.end(),[](const auto& write) { return write.image || write.dcc_keys; })) {
  PerfStats::Add(PerfStats::Counter::GuestDispatchBufferOnlyGroups,1);
  PerfStats::Add(PerfStats::Counter::GuestDispatchBufferOnlyCopies,published.size());
 }
}
bool RenderExecutor::ResidentGuestComputeKeysCurrent(const GuestComputePairResources& pair) {
 for(const auto& keys:pair.dcc_keys) {
  if(!keys.size) continue;
  std::vector<uint8_t> current(keys.size);
  if(pair.owner->CopyBacking(keys.address,current)!=LibKernel::Memory::DirectCpuStatus::Ready ||
     !TextureCache::GuestDccUncompressed(current)) return false;
 }
 return true;
}

bool RenderExecutor::ResidentGuestComputeImageCurrent(GuestComputePairResources& pair,bool retain_handle) {
 auto& cache=m_context.GetTextureCache();
 std::scoped_lock lock(cache.m_lock);
 const auto& info=pair.consumer_image;
 const auto images=cache.FindImagesInRegion(info.data.address,info.data.size);
 if(images.size()!=1 || images.front()!=pair.producer_image) return false;
 const auto& image=cache.m_slot_images[pair.producer_image];
 if(!image.registered || image.IsGpuModified()==pair.producer_published || image.IsCpuDirty() || image.IsBufferModified() ||
    image.binding.needs_rebind || image.info.HasMetadata() ||
    image.info.resources.levels!=info.resources.levels || !TextureCache::SameBacking(image.info,info,true)) return false;
 if(retain_handle) pair.producer_handle=image.backing.image;
 return pair.producer_handle && image.backing.image==pair.producer_handle;
}

bool RenderExecutor::DeferResidentGuestComputeLabel(uint64_t value) {
 constexpr bool enabled = Common::GuestMemory::FexBuild; // frozen at its validated value
 if(!enabled || !m_resident_compute_pair || GpuCapture::Recording() || !CpPipeline::BackIdle() ||
    !m_context.GetCommandScheduler().NoPrivateCallbacksGuest()) return false;
 auto& pair=*m_resident_compute_pair;
 if(!pair.publish_before_label || pair.producer_published || pair.deferred_label || !pair.consumer_write) return false;
 // The admitted global continuation has no guest memory or IRQ effects between this label and B.
 pair.deferred_label=value;
 return true;
}

void RenderExecutor::PublishResidentGuestComputeProducer() {
 RenderContextLock lock(m_context.GetMutex());
 auto& pair=*m_resident_compute_pair;
 if(pair.producer_published || pair.deferred_label || !ResidentGuestComputeImageCurrent(pair)) EXIT("GUEST_COMPUTE_REFUSED phase=resident_release_image");
 PerfStats::GuestDispatchProfileScope profile;
 PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchPublishNs,PerfStats::t_profile_guest_dispatch_scope);
 try {
  // The guest can observe the render result once RELEASE exposes the label.
  PublishGuestComputeResources(*pair.owner,std::span(&pair.image,1),true,/*allow_mirror=*/false);
  pair.producer_published=true;
 } catch(const std::exception& exception) {
  EXIT("GUEST_COMPUTE_REFUSED phase=resident_release exception=%s\n",exception.what());
 }
}

bool RenderExecutor::GuestIndirectComputeImagesCurrent(GuestIndirectComputeResources& group,const PreparedBindings& bindings) {
 auto& cache=m_context.GetTextureCache();
 std::scoped_lock lock(cache.m_lock);
 for(size_t i=0;i<group.images.size();++i) {
  const auto& range=group.images[i];
  const auto binding=std::ranges::find_if(bindings.images,[&](const auto& candidate) {
   return candidate.image_id && candidate.desc.info.data==range && candidate.desc.type==TextureCache::BindingType::Storage;
  });
  if(binding==bindings.images.end()) return false;
  const auto ids=cache.FindImagesInRegion(range.address,range.size);
  if(ids.size()!=1 || ids.front()!=binding->image_id) return false;
  const auto& image=cache.m_slot_images[ids.front()];
  if(!image.registered || !image.backing.image || image.IsCpuDirty() || image.IsBufferModified() ||
     image.binding.needs_rebind || image.info.HasMetadata()) return false;
  if(group.dispatched && (!image.IsGpuModified() || group.ids[i]!=ids.front() || group.handles[i]!=image.backing.image))
   return false;
  group.ids[i]=ids.front();
  group.handles[i]=image.backing.image;
 }
 return true;
}

void RenderExecutor::PublishResidentGuestComputePair(bool consumed,bool retain_consumer) {
 if(!m_resident_compute_pair) return;
 RenderContextLock lock(m_context.GetMutex());
 auto pair=std::move(*m_resident_compute_pair);
 m_resident_compute_pair.reset();
 if((!pair.producer_published || consumed) && !ResidentGuestComputeImageCurrent(pair))
  EXIT("GUEST_COMPUTE_REFUSED phase=resident_publication_image_changed\n");
 try {
  if(pair.dcc_keys[0].size) {
   EXIT_IF(!pair.consumer_write || pair.producer_published || pair.deferred_label || retain_consumer);
   const std::array writes{pair.image,pair.dcc_keys[0],*pair.consumer_write,pair.dcc_keys[1]};
   PublishGuestComputeResources(*pair.owner,std::span(writes).first(consumed ? 4 : 2),true,/*allow_mirror=*/false);
  } else if(pair.producer_published) {
   if(consumed && pair.consumer_write) PublishGuestComputeResources(*pair.owner,std::span(&*pair.consumer_write,1),true);
  } else {
   const auto* deferred_release=pair.deferred_label ? &pair : nullptr;
   const bool keep=retain_consumer && consumed && pair.consumer_write && deferred_release &&
       m_context.RetainGuestComputeImage({pair.consumer_write->address,pair.consumer_write->size});
   if(consumed && pair.consumer_write && !keep) {
    const std::array writes{pair.image,*pair.consumer_write};
    PublishGuestComputeResources(*pair.owner,writes,true,/*allow_mirror=*/true,deferred_release);
   } else {
    PublishGuestComputeResources(*pair.owner,std::span(&pair.image,1),true,/*allow_mirror=*/true,deferred_release);
   }
  }
  ResetBindings();
  m_context.EndGuestComputeResources();
 } catch(const std::exception& exception) {
  EXIT("GUEST_COMPUTE_REFUSED phase=resident_publication exception=%s\n",exception.what());
 }
 if(pair.deferred_label && PerfStats::GuestComputeFlowEnabled())
  std::fprintf(stderr,"GUEST_COMPUTE_BATCH_RELEASE consumed=%u bytes=%llu\n",unsigned(consumed),static_cast<unsigned long long>(pair.image.size));
 if(consumed) {
  if(pair.dcc_keys[0].size && PerfStats::BindProfEnabled())
   std::fprintf(stderr,"GUEST_COMPUTE_RESIDENT_DCC_PAIR bytes=%llu\n",static_cast<unsigned long long>(pair.image.size));
  if(pair.publish_before_label) std::fprintf(stderr,"GUEST_COMPUTE_GLOBAL_PAIR bytes=%llu\n",static_cast<unsigned long long>(pair.image.size));
  std::fprintf(stderr,"GUEST_COMPUTE_RESIDENT_PAIR bytes=%llu\n",static_cast<unsigned long long>(pair.image.size));
 }
}

// Counts each entry by its status: a retried dispatch enters again (PERF entries).
LibKernel::Memory::DirectCpuStatus RenderExecutor::DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, bool async_compute, const std::shared_ptr<const ComputeCodeSnapshot>& guest_code, std::chrono::steady_clock::time_point prepare_deadline, std::shared_ptr<const ComputeCpuSnapshot>* observed, GuestComputePairPreparation* pair_preparation, const std::shared_ptr<const ComputeCpuSnapshot>& resident_consumer,bool retain_consumer,GuestRange borrowed,const std::shared_ptr<const ComputeCpuSnapshot>& borrowed_cpu,bool keep_borrowed,bool overwrite_borrowed,const GuestIndirectComputePreparation* indirect_group) {
	auto status=DispatchDirectImpl(buffer,thread_group_x,thread_group_y,thread_group_z,mode,async_compute,guest_code,prepare_deadline,observed,pair_preparation,resident_consumer,retain_consumer,borrowed,borrowed_cpu,keep_borrowed,overwrite_borrowed,indirect_group);
	PerfStats::Add(PerfStats::Counter(uint32_t(PerfStats::Counter::DispatchDirectReady)+uint32_t(status)),1);
	return status;
}

LibKernel::Memory::DirectCpuStatus RenderExecutor::DispatchDirectImpl(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, bool async_compute, const std::shared_ptr<const ComputeCodeSnapshot>& guest_code, std::chrono::steady_clock::time_point prepare_deadline, std::shared_ptr<const ComputeCpuSnapshot>* observed, GuestComputePairPreparation* pair_preparation, const std::shared_ptr<const ComputeCpuSnapshot>& resident_consumer,bool retain_consumer,GuestRange borrowed,const std::shared_ptr<const ComputeCpuSnapshot>& borrowed_cpu,bool keep_borrowed,bool overwrite_borrowed,const GuestIndirectComputePreparation* indirect_group) {
	PerfStats::ScopedTimer perf_timer(PerfStats::Counter::DispatchNs, PerfStats::Counter::DispatchCount);
	PerfStats::GuestDispatchProfileScope guest_dispatch_profile;
	PerfStats::NoteWork();
	CpSplitProf::ItemScope split_item(CpSplitProf::ItemKind::Dispatch);
	EXIT_IF(buffer.IsInvalid());
	if (resident_consumer) {
		if(!m_context.GetCommandScheduler().NoPrivateCallbacksGuest()) return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
	} else {
		m_context.GetCommandScheduler().StartOperation();
	}
	auto& sh_ctx = buffer.GetShaders();

	if (thread_group_x == 0 || thread_group_y == 0 || thread_group_z == 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: skipping zero-sized dispatch groups=%ux%ux%u "
			     "mode=0x%08" PRIx32 " shader=0x%016" PRIx64 "\n",
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     sh_ctx.GetCs().cs_regs.data_addr);
		}
		return LibKernel::Memory::DirectCpuStatus::Ready;
	}

 std::shared_ptr<const ComputeCpuSnapshot> owned_cpu;
 std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> resource_owner;
 std::vector<GuestComputeWrite> resource_writes;
 GuestComputePairResources pair;
 GuestIndirectComputeResources group;
 const auto prepare_single=[&](const ComputeCpuSnapshot& cpu) {
  LibKernel::Memory::DirectCpuStatus status;
  LibKernel::Memory::GpuCodeRefusal resource_refusal{};
  {
   PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchBatchNs,PerfStats::t_profile_guest_dispatch_scope);
   LibKernel::Memory::GpuCodeRefusalScope scope(resource_refusal);
   status=PrepareGuestComputeResources(cpu,resource_owner,resource_writes,borrowed,overwrite_borrowed);
  }
  if(status!=LibKernel::Memory::DirectCpuStatus::Ready && !borrowed.Empty()) {
   if(PerfStats::GuestComputeFlowEnabled()) {
    const auto* site=resource_refusal.site ? resource_refusal.site : "batch";
    if(std::strcmp(site,"gpu_resource.live_lease")==0) {
     const auto& d=resource_refusal.details;
     std::fprintf(stderr,"GUEST_COMPUTE_BORROW_REFUSED site=%s request=%llx+%llx physical=%llx+%llx rights=%llx held=%llx+%llx held_physical=%llx+%llx held_access=%llu\n",
                  site,(unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],
                  (unsigned long long)d[4],(unsigned long long)d[5],(unsigned long long)d[6],(unsigned long long)d[7],
                  (unsigned long long)d[8],(unsigned long long)d[9]);
    } else {
     std::fprintf(stderr,"GUEST_COMPUTE_BORROW_REFUSED site=%s\n",site);
    }
   }
   return status;
  }
  if(status==LibKernel::Memory::DirectCpuStatus::RetryMutation || status==LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
   RecordGuestComputeSuspension("compute_resource_batch",status,resource_refusal.site);
   if(resource_refusal.site && std::strcmp(resource_refusal.site,"compute.scope.texture_lock")==0) {
    static std::atomic_flag logged=ATOMIC_FLAG_INIT;
    if(!logged.test_and_set(std::memory_order_relaxed)) std::fprintf(stderr,"GUEST_COMPUTE_RESOURCE_RETRY site=%s shader=%llx address=%llx size=%llx\n",resource_refusal.site,static_cast<unsigned long long>(cpu.code->hash),static_cast<unsigned long long>(resource_refusal.details[0]),static_cast<unsigned long long>(resource_refusal.details[1]));
   }
   return LibKernel::Memory::DirectCpuStatus::RetryMutation;
  }
  if(status!=LibKernel::Memory::DirectCpuStatus::Ready) std::fprintf(stderr,"GUEST_RESOURCE_REFUSAL fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx shader=%llx\n",resource_refusal.fields ? resource_refusal.fields : "absent",(unsigned long long)resource_refusal.details[0],(unsigned long long)resource_refusal.details[1],(unsigned long long)resource_refusal.details[2],(unsigned long long)resource_refusal.details[3],(unsigned long long)resource_refusal.details[4],(unsigned long long)resource_refusal.details[5],(unsigned long long)resource_refusal.details[6],(unsigned long long)resource_refusal.details[7],(unsigned long long)resource_refusal.details[8],(unsigned long long)resource_refusal.details[9],static_cast<unsigned long long>(cpu.code ? cpu.code->hash : 0));
  if(status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=resources status=%u site=%s\n",unsigned(status),resource_refusal.site ? resource_refusal.site : "absent");
  return status;
 };
 const auto cleanup=[this](void*) {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchCleanupNs,PerfStats::t_profile_guest_dispatch_scope);
  RenderContextLock lock(m_context.GetMutex());ResetBindings();m_context.EndGuestComputeResources();
 };
 std::unique_ptr<void,decltype(cleanup)> resource_scope(nullptr,cleanup);
 bool carry_borrowed=false;
 try {
	if (resident_consumer) {
		if(!m_resident_compute_pair || !ResidentGuestComputeImageCurrent(*m_resident_compute_pair) ||
		   !ResidentGuestComputeKeysCurrent(*m_resident_compute_pair))
			return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		owned_cpu=resident_consumer;
	} else if(indirect_group) {
		RenderContextLock lock(m_context.GetMutex());
		if(GpuCapture::Recording() || !CpPipeline::BackIdle() || Config::ReadbackStorageImagesEnabled() ||
		   m_context.GetBufferCache().HasAsyncReadbacks() || m_context.GuestComputeOwner())
			return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		LibKernel::Memory::GpuCodeRefusal refusal{};
		const LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
		const auto status=PrepareGuestIndirectComputeResources(*indirect_group,group);
		if(status!=LibKernel::Memory::DirectCpuStatus::Ready) {
			if(PerfStats::BindProfEnabled()) std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_REFUSED status=%u site=%s\n",unsigned(status),refusal.site ? refusal.site : "resources");
			return status;
		}
		owned_cpu=indirect_group->cpu;
		resource_owner=group.owner;
	} else if (Common::GuestMemory::base!=0 && sh_ctx.GetCs().cs_regs.data_addr) {
        const auto& code=guest_code;
        if(!borrowed.Empty() && (!borrowed_cpu || borrowed_cpu->code!=code))
         return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
        auto status=code && code->guest_address==sh_ctx.GetCs().cs_regs.data_addr && ComputeCodeSnapshotCurrent(*code) ? LibKernel::Memory::DirectCpuStatus::Ready : LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
		if (status!=LibKernel::Memory::DirectCpuStatus::Ready && !borrowed.Empty()) return status;
		if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=code status=%u\n",unsigned(status));
		auto cpu=borrowed_cpu;
		LibKernel::Memory::GpuCodeRefusal diagnostic{};
		{
			PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchCpuPrepareNs,PerfStats::t_profile_guest_dispatch_scope);
			if (pair_preparation && !pair_preparation->label32 && !pair_preparation->writeback) {
				// Use the same bounded reader for both stages so the common scope can verify their backing.
				LibKernel::Memory::GpuCodeRefusal projection_refusal{};
				LibKernel::Memory::GpuCodeRefusalScope scope(projection_refusal);
				status=m_context.GetPipelineCache().PrepareGuestComputeCpu(sh_ctx.GetCs(),mode,thread_group_x,thread_group_y,thread_group_z,async_compute,code,prepare_deadline,cpu,/*projected_consumer=*/true);
				if (status!=LibKernel::Memory::DirectCpuStatus::Ready && PerfStats::GuestComputeFlowEnabled())
					std::fprintf(stderr,"GUEST_COMPUTE_GLOBAL_PRODUCER_PREPARE status=%u site=%s\n",unsigned(status),projection_refusal.site ? projection_refusal.site : "absent");
			}
			if (!cpu) {
				LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
				status=m_context.GetPipelineCache().PrepareGuestComputeCpu(sh_ctx.GetCs(),mode,thread_group_x,thread_group_y,thread_group_z,async_compute,code,prepare_deadline,cpu);
			}
		}
		const bool expired=std::chrono::steady_clock::now()>=prepare_deadline;
		if(expired) status=LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
		if (status!=LibKernel::Memory::DirectCpuStatus::Ready && !borrowed.Empty()) {
			if(PerfStats::GuestComputeFlowEnabled())
				std::fprintf(stderr,"GUEST_COMPUTE_BORROW_REFUSED site=%s\n",diagnostic.site ? diagnostic.site : "cpu_prepare");
			return status;
		}
		if (cpu && !borrowed.Empty() && (cpu->has_address_writes || cpu->plan.info.uses_dma || cpu->plan.info.uses_gds || cpu->plan.info.uses_image_heap))
			return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		if(status==LibKernel::Memory::DirectCpuStatus::RetryMutation || status==LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
			RecordGuestComputeSuspension("compute_cpu_prepare",status,diagnostic.site);
			return LibKernel::Memory::DirectCpuStatus::RetryMutation;
		}
		if (status!=LibKernel::Memory::DirectCpuStatus::Ready) {
			char line[2048];
			const int length=std::snprintf(line,sizeof(line),"COMPUTE_PREPARE_REFUSAL site=%s fields=%s literal=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx status=%u captured_status_present=%u captured_status=%u deadline_expired=%u shader=%llx mode=%x groups=%u,%u,%u\n",diagnostic.site ? diagnostic.site : "absent",diagnostic.fields ? diagnostic.fields : "absent",diagnostic.literal ? diagnostic.literal : "absent",(unsigned long long)diagnostic.details[0],(unsigned long long)diagnostic.details[1],(unsigned long long)diagnostic.details[2],(unsigned long long)diagnostic.details[3],(unsigned long long)diagnostic.details[4],(unsigned long long)diagnostic.details[5],(unsigned long long)diagnostic.details[6],(unsigned long long)diagnostic.details[7],(unsigned long long)diagnostic.details[8],(unsigned long long)diagnostic.details[9],unsigned(status),unsigned(diagnostic.site!=nullptr),unsigned(diagnostic.status),unsigned(expired),(unsigned long long)code->guest_address,mode,thread_group_x,thread_group_y,thread_group_z);
			if (length<0 || size_t(length)>=sizeof(line)) std::fputs("COMPUTE_PREPARE_REFUSAL site=absent fields=absent literal=absent values=absent captured_status_present=0 format_error=1\n",stderr);
			else std::fputs(line,stderr);
			std::fflush(stderr);
			return status;
		}
		if (observed) *observed=cpu;
  if(borrowed.Empty() && cpu->plan.info.buffers.size()==1 && cpu->plan.info.images.empty() && cpu->plan.info.samplers.empty()) {
   RenderContextLock lock(m_context.GetMutex());
   uint64_t address=0,size=0;std::array<uint32_t,4> values{};
   if(ResolveGuestComputeBufferFill(*cpu,address,size,values)) {
    {
     PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchFillNs,PerfStats::t_profile_guest_dispatch_scope);
     status=m_context.ExecuteGuestComputeBufferFill(*cpu);
    }
    if(status==LibKernel::Memory::DirectCpuStatus::RetryMutation || status==LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
     RecordGuestComputeSuspension("compute_fill",status);
     return LibKernel::Memory::DirectCpuStatus::RetryMutation;
    }
    if(status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=fill status=%u\n",unsigned(status));
    return LibKernel::Memory::DirectCpuStatus::Ready;
   }
  }
  if(pair_preparation) {
   auto& next=*pair_preparation;
   {
    LibKernel::Memory::GpuCodeRefusal refusal{};
    const LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
    next.cpu_status=m_context.GetPipelineCache().PrepareGuestComputeCpu(next.registers,next.mode,next.groups[0],next.groups[1],next.groups[2],async_compute,next.consumer_code,prepare_deadline,next.consumer,/*projected_consumer=*/true);
    if(refusal.site) next.site=refusal.site;
   }
  }
  RenderContextLock lock(m_context.GetMutex());
  if(pair_preparation) {
   auto& next=*pair_preparation;
   if(next.consumer && !next.consumer->resources.images.empty()) {
    LibKernel::Memory::GpuCodeRefusal refusal{};
    const LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
    next.admission=PrepareGuestComputePairResources(*cpu,*next.consumer,next.label64,next.label32,next.writeback,pair);
    next.site=refusal.site ? refusal.site : "compute.pair.lease";
    if(next.admission==LibKernel::Memory::DirectCpuStatus::Ready) {
     resource_owner=pair.owner;
     resource_writes.push_back(pair.image);
     if(pair.dcc_keys[0].size) resource_writes.push_back(pair.dcc_keys[0]);
    }
   }
  }
  if(!resource_owner && (status=prepare_single(*cpu))!=LibKernel::Memory::DirectCpuStatus::Ready) return status;
  owned_cpu=std::move(cpu);
	}
	RenderContextLock lock(m_context.GetMutex());
	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		LOGF("GraphicsRenderDispatchDirect: temporary: ignoring dispatch with null CS shader, "
		     "groups=%ux%ux%u mode=%u\n",
		     thread_group_x, thread_group_y, thread_group_z, mode);
		return LibKernel::Memory::DirectCpuStatus::Ready;
	}
	const ImportShaderScope import_scope(m_context.GetBufferCache(), sh_ctx.GetCs().cs_regs.data_addr);
	NoteEmptyProgram(sh_ctx.GetCs().cs_regs.data_addr);

	constexpr uint32_t DISPATCH_INITIATOR_BASE_BITS =
	    0x41u | Pm4::COMPUTE_DISPATCH_INITIATOR_FORCE_START_AT_000;
	constexpr uint32_t DISPATCH_INITIATOR_MODIFIER_BITS = 0xa038u;
	constexpr uint32_t DISPATCH_INITIATOR_KNOWN_MASK =
	    DISPATCH_INITIATOR_BASE_BITS | DISPATCH_INITIATOR_MODIFIER_BITS;

	const uint32_t unknown_mode_bits = mode & ~DISPATCH_INITIATOR_KNOWN_MASK;
	if (unknown_mode_bits != 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: unknown dispatch initiator bits "
			     "mode=0x%08" PRIx32 " unknown=0x%08" PRIx32 " shader=0x%016" PRIx64
			     " groups=%ux%ux%u\n",
			     mode, unknown_mode_bits, sh_ctx.GetCs().cs_regs.data_addr, thread_group_x,
			     thread_group_y, thread_group_z);
		}
	}

	const auto& cs_regs = sh_ctx.GetCs();

	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	const bool use_thread_dimensions =
	    (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	input_info.dispatch_thread_dimensions = use_thread_dimensions;
	input_info.workgroup_counts[0]        = thread_group_x;
	input_info.workgroup_counts[1]        = thread_group_y;
	input_info.workgroup_counts[2]        = thread_group_z;
	if (use_thread_dimensions) {
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			const auto threads = input_info.workgroup_counts[axis];
			input_info.workgroup_counts[axis] = threads / size + (threads % size != 0u);
		}
	}
	// Unless the initiator forces the start to zero, the dispatch runs the groups from COMPUTE_START_X/Y/Z
	// to the packet's dimensions, which are then ends and not counts (Mesa radv_emit_dispatch_packets;
	// its thread-dimension variant also leaves the start in groups). Everything indexed by a group ID
	// (workgroup_counts, dispatch_threads_num) keeps the ends.
	std::array<uint32_t, 3> start {};
	if ((mode & Pm4::COMPUTE_DISPATCH_INITIATOR_FORCE_START_AT_000) == 0) {
		start = cs_regs.cs_regs.start;
	}
	input_info.dispatch_base = start != std::array<uint32_t, 3> {};
	if (input_info.dispatch_base) {
		static std::atomic<bool> logged {false};
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			LOGF("GraphicsRenderDispatchDirect: start=%ux%ux%u end=%ux%ux%u mode=0x%08" PRIx32
			     " shader=0x%016" PRIx64 "\n",
			     start[0], start[1], start[2], thread_group_x, thread_group_y, thread_group_z, mode,
			     cs_regs.cs_regs.data_addr);
		}
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			if (start[axis] >= input_info.workgroup_counts[axis]) {
				return LibKernel::Memory::DirectCpuStatus::Ready;
			}
		}
	}
	m_context.GetImageHeap().BeginDraw();
	bool found_program = false;
	{
		CpSplitProf::LookupScope lookup;
		found_program = static_cast<bool>(owned_cpu ? m_context.GetPipelineCache().GetPreparedComputeProgram(cs_regs,input_info,*owned_cpu) : m_context.GetPipelineCache().GetComputeProgram(cs_regs,input_info));
	}
	if (!found_program) return resident_consumer || indirect_group || !borrowed.Empty() ? LibKernel::Memory::DirectCpuStatus::UnsupportedDomain : LibKernel::Memory::DirectCpuStatus::Ready;
	if (use_thread_dimensions) {
		input_info.dispatch_threads_num[0]    = thread_group_x;
		input_info.dispatch_threads_num[1]    = thread_group_y;
		input_info.dispatch_threads_num[2]    = thread_group_z;
	}

	const auto& program   = *input_info.stage.program;
	const auto& resources = *input_info.stage.resources;
	if (!owned_cpu && !input_info.dispatch_base && resources.specialization_reads.empty() &&
	    (TryConsumeComputeMetaClear(input_info, buffer) ||
	     TryConsumeComputeFill(input_info, buffer, thread_group_x, thread_group_y,
	                           thread_group_z, mode))) {
		ResetBindings();
		return LibKernel::Memory::DirectCpuStatus::Ready;
	}

	if (use_thread_dimensions) {
		thread_group_x = input_info.workgroup_counts[0];
		thread_group_y = input_info.workgroup_counts[1];
		thread_group_z = input_info.workgroup_counts[2];
	}

	buffer.EndRendering();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
 if(owned_cpu && !resident_consumer) {
  // Pipeline creation only needs the retained snapshot and can block in the driver.
  // Keep CPU page access until the pipeline is ready and we are about to bind resources.
  const auto& cpu=owned_cpu;
  if(!ComputeCodeSnapshotCurrent(*cpu->code)) {
   if(indirect_group) return LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
   if(!borrowed.Empty()) return LibKernel::Memory::DirectCpuStatus::RetryMutation;
   EXIT("GUEST_COMPUTE_REFUSED phase=code_after_pipeline\n");
  }
  using LibKernel::Memory::DirectCpuStatus;
  LibKernel::Memory::GpuCodeRefusal scope_refusal{};
  const auto begin_scope=[&] {
   resource_scope.reset(&m_context);
   LibKernel::Memory::GpuCodeRefusalScope scope(scope_refusal);
   return m_context.BeginGuestComputeResources(resource_owner,true,{},borrowed,overwrite_borrowed);
  };
  // The next dispatch can overwrite the still-protected image. Publish this dispatch's other image normally.
  carry_borrowed=keep_borrowed &&
                 (overwrite_borrowed || (resource_writes.size()==1 && resource_writes.front().image && !resource_writes.front().dcc_keys)) &&
                 (!m_context.HasRetainedGuestLabel() || m_context.SignalRetiredGuestLabel());
  auto status=begin_scope();
  if(indirect_group) {
   if(status!=DirectCpuStatus::Ready) return status;
   const auto& code=*cpu->code;
   const std::span words(reinterpret_cast<const uint8_t*>(code.code.data()),std::span(code.code).size_bytes());
   if(!ComputeCodeSnapshotCurrent(code) || !group.owner->MatchesBacking(code.guest_address,words) ||
      !cpu->ProjectedReadsMatch(*group.owner) || !group.owner->MatchesBacking(indirect_group->arguments.address,indirect_group->bytes))
    return DirectCpuStatus::CoherenceUnavailable;
   for(const auto& write:group.writes) {
    if(!write.dcc_keys) continue;
    std::vector<uint8_t> keys(write.size);
    if(group.owner->CopyBacking(write.address,keys)!=DirectCpuStatus::Ready || !TextureCache::GuestDccUncompressed(keys))
     return DirectCpuStatus::CoherenceUnavailable;
   }
  }
  if(pair.owner) {
   const auto code_matches=[&](const ComputeCodeSnapshot& code) {
    const std::span bytes(reinterpret_cast<const uint8_t*>(code.code.data()),code.code.size()*sizeof(uint32_t));
    return pair.owner->MatchesBacking(code.guest_address,bytes) && ComputeCodeSnapshotCurrent(code);
   };
   const bool code_live=status==DirectCpuStatus::Ready &&
       code_matches(*cpu->code) && (!pair.publish_before_label || code_matches(*pair_preparation->consumer_code));
   const bool srt_live=code_live && cpu->ProjectedReadsMatch(*pair.owner) && pair_preparation->consumer->ProjectedReadsMatch(*pair.owner);
   const bool keys_live=srt_live && ResidentGuestComputeKeysCurrent(pair);
   if(keys_live && pair_preparation->retain_output) {
    status=LibKernel::Memory::PrepareDirectCpu(pair.label64_write);
    if(status==DirectCpuStatus::Ready && !pair.publish_before_label) status=LibKernel::Memory::PrepareDirectCpu(pair.labels[0]);
   }
   if(keys_live && status==DirectCpuStatus::Ready) {
    pair_preparation->image_bytes=pair.image.size;
    pair_preparation->site="compute.pair.code_live";
   } else {
    pair_preparation->admission=status==DirectCpuStatus::Ready ? DirectCpuStatus::CoherenceUnavailable : status;
    pair_preparation->site=scope_refusal.site ? scope_refusal.site : (keys_live ? "compute.pair.label64_prepare" :
        (srt_live ? "compute.pair.dcc_keys" : (code_live ? "compute.pair.srt_bytes" : "compute.pair.code_bytes")));
    resource_scope.reset();
    resource_owner.reset();
    pair={};
    scope_refusal={};
    status=prepare_single(*cpu);
    if(status!=DirectCpuStatus::Ready) return status;
    status=begin_scope();
   }
  }
  if(status!=LibKernel::Memory::DirectCpuStatus::Ready) {
   resource_scope.reset();
   if(!borrowed.Empty()) return status;
   const auto& details=scope_refusal.details;
   if(status==LibKernel::Memory::DirectCpuStatus::RetryAuthority) {
    RecordGuestComputeSuspension("compute_resource_scope",status,scope_refusal.site);
    static std::atomic_flag logged=ATOMIC_FLAG_INIT;
    if(!logged.test_and_set(std::memory_order_relaxed)) std::fprintf(stderr,"GUEST_COMPUTE_SCOPE_RETRY site=%s shader=%llx address=%llx size=%llx\n",scope_refusal.site ? scope_refusal.site : "absent",static_cast<unsigned long long>(cpu->code->hash),static_cast<unsigned long long>(details[0]),static_cast<unsigned long long>(details[1]));
    return LibKernel::Memory::DirectCpuStatus::RetryMutation;
   }
   EXIT("GUEST_COMPUTE_REFUSED phase=resource_scope status=%u site=%s shader=%llx fields=%s values=%llx,%llx,%llx,%llx\n",
        unsigned(status),scope_refusal.site ? scope_refusal.site : "absent",static_cast<unsigned long long>(cpu->code->hash),scope_refusal.fields ? scope_refusal.fields : "none",
        static_cast<unsigned long long>(details[0]),static_cast<unsigned long long>(details[1]),static_cast<unsigned long long>(details[2]),static_cast<unsigned long long>(details[3]));
  }
  if(!borrowed.Empty()) {
   const auto& code=*cpu->code;
   const std::span bytes(reinterpret_cast<const uint8_t*>(code.code.data()),code.code.size()*sizeof(uint32_t));
   if(!ComputeCodeSnapshotCurrent(code) || !resource_owner->MatchesBacking(code.guest_address,bytes) ||
      !cpu->ProjectedReadsMatch(*resource_owner)) {
    if(PerfStats::GuestComputeFlowEnabled()) std::fputs("GUEST_COMPUTE_BORROW_REFUSED site=protected_snapshot\n",stderr);
    return DirectCpuStatus::CoherenceUnavailable;
   }
  }
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchAnchorsNs,PerfStats::t_profile_guest_dispatch_scope);
  // Create covering anchors first; partial aliases cannot grow StreamScore while being bound.
  std::vector<GuestRange> cache_ranges;cache_ranges.reserve(resource_owner->Requests().size());
  for(const auto& request:resource_owner->Requests()) {
   if(request.pm4_exact_read) continue;
   const auto canonical=resource_owner->CanonicalAddress(request.address,request.size);
   if(!canonical) throw std::runtime_error("GUEST_COMPUTE_REFUSED cache_not_admitted");
   if(indirect_group && m_context.RetainedGuestImageId({canonical,request.size})) continue;
   cache_ranges.push_back({canonical,request.size});
  }
  std::stable_sort(cache_ranges.begin(),cache_ranges.end(),[](const auto& a,const auto& b){return a.size>b.size;});
  for(const auto& range:cache_ranges) if(!m_context.GetBufferCache().CanReadMemoryExact(range.address,range.size)) (void)m_context.GetBufferCache().FindBuffer(range.address,range.size);
 }
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	const auto binds_resident_image=[&] {
		return std::ranges::any_of(bindings.images,[&](const auto& binding) {
			return binding.image_id==m_resident_compute_pair->producer_image &&
			       binding.desc.info.data==m_resident_compute_pair->consumer_image.data;
		});
	};
	if (resident_consumer && !binds_resident_image()) {
		ResetBindings();
		return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
	}
 if(!borrowed.Empty()) {
  const auto image=m_context.BorrowedGuestImage(borrowed,overwrite_borrowed);
  const auto type=overwrite_borrowed ? TextureCache::BindingType::Storage : TextureCache::BindingType::Texture;
  if(!image || std::ranges::none_of(bindings.images,[&](const auto& binding) {
   return binding.image_id==image && binding.desc.info.data==borrowed && binding.desc.type==type;
  })) {
   if(PerfStats::GuestComputeFlowEnabled()) std::fputs("GUEST_COMPUTE_BORROW_REFUSED site=binding\n",stderr);
   return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
  }
 }
	if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
		std::copy(std::begin(input_info.dispatch_threads_num), std::end(input_info.dispatch_threads_num),
		          bindings.shader_data.begin() + program.bindings.dispatch_thread_dword);
	}
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	FindBuffers(std::span {&descriptor_stage, 1u});
	if (program.info.uses_dma && Common::GuestMemory::base == 0) {
		static std::atomic<uint32_t> bda_logs {0};
		if (m_context.GetBufferCache().ImportShader() != 0 && bda_logs.fetch_add(1) < 16) {
			LOGF("BufferCache: KYTY_MEM_IMPORT shader 0x%016" PRIx64 " also reads by device address\n",
			     m_context.GetBufferCache().ImportShader());
		}
		m_context.PrepareBda();
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	if (program.info.uses_image_heap) {
		PerfStats::ScopedTimer heap_timer(PerfStats::Counter::BindHeapNs, PerfStats::BindProfEnabled());
		m_context.GetImageHeap().Rebind(*this);
	}
	// Every native binding is registered and current here, and resident images keep no guest siblings (KeepBeside):
	// RebindImages resolves nothing again and frees no image.
	RebindImages(bindings);
	if (resident_consumer) {
		const bool producer_current=ResidentGuestComputeImageCurrent(*m_resident_compute_pair);
		if (!producer_current || !binds_resident_image()) {
			if (!producer_current && !m_resident_compute_pair->producer_published)
				throw std::runtime_error("GUEST_COMPUTE_REFUSED resident_image_changed_during_binding");
			ResetBindings();
			return LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
		}
	}
	if(indirect_group && (!GuestIndirectComputeImagesCurrent(group,bindings) ||
	   (m_context.HasRetainedGuestImages() &&
	    (m_context.RetainedGuestImageId(group.images[0])!=group.ids[0] ||
	     m_context.RetainedGuestImageId(group.images[1])!=group.ids[1]))))
		return LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
	BindSharedMemory(m_context, input_info, bindings);
	{
		BufferCache::UploadBatch upload_batch(m_context.GetBufferCache(), true);
		RebindBuffers(bindings);
	}

	// From here on, only this dispatch's own bindings, image layout transitions (ordered by their
	// own tracked accesses), its barrier and the dispatch are recorded: a dispatch chain stays open.
	// The image heap commit may record more, so it closes the chain first.
	bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage);
	has_storage_writes =
	    std::any_of(program.info.images.begin(), program.info.images.end(),
	                [](const auto& image) {
		                return image.written &&
		                       image.resource_class ==
		                           ShaderRecompiler::IR::ImageResourceClass::Storage;
	                }) ||
	    has_storage_writes;
	// Biased dispatches publish their writes after the dispatch: keep its trailing barrier, no chain.
	const int                        chain_mode = Common::GuestMemory::base != 0 ? 0 : DispatchChainMode();
	CommandBuffer::DispatchRecording recording(buffer, chain_mode != 0 && !program.info.uses_image_heap,
	                                           has_storage_writes);
	auto              vk_buffer        = buffer.Handle();
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	if (HasShaderBufferWrites(input_info.stage)) {
		CpSplitProf::NoteItemWrites();
	}
	if (chain_mode != 0) {
		ChainDispatchBarrier(m_context, buffer, vk_buffer, input_info, bindings, has_storage_writes,
		                     m_chain_accesses, m_chain_guest_accesses);
	} else if (has_storage_writes) {
		// A host fence used to serialize every dispatch. Preserve its read-before-write ordering
		// while allowing the queue to execute asynchronously.
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	if (Config::GraphicsDebugDumpEnabled()) {
		const auto sampled_images = std::count_if(
		    program.info.images.begin(), program.info.images.end(), [](const auto& image) {
			    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
		    });
		const uint32_t frame_num = static_cast<uint32_t>(m_context.GetGpu().GetFrameNum());
		LOGF("GraphicsRenderDispatchDirect: frame=%u shader=0x%016" PRIx64
		     " hash=0x%016" PRIx64 " tick=%" PRIu64 " completed_tick=%" PRIu64
		     " groups=%ux%ux%u mode=0x%08" PRIx32 " local=%ux%ux%u "
		     "buffers=%zu textures=%zu sampled=%zu storage=%zu samplers=%zu push=%u\n",
		     frame_num, sh_ctx.GetCs().cs_regs.data_addr, program.shader_hash,
		     m_context.GetCommandScheduler().CurrentTick(),
		     m_context.GetCommandScheduler().GetMasterSemaphore().KnownGpuTick(),
		     thread_group_x, thread_group_y, thread_group_z, mode,
		     input_info.threads_num[0], input_info.threads_num[1],
		     input_info.threads_num[2], program.info.buffers.size(), program.info.images.size(),
		     sampled_images, program.info.images.size() - sampled_images,
		     program.info.samplers.size(),
		     program.bindings.UsesPushData()
		         ? static_cast<uint32_t>(sizeof(ShaderRecompiler::IR::PushData))
		         : 0u);
		for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
			const auto& buffer = program.info.buffers[i];
			const auto  r      = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			LOGF("  CS buffer[%u]: source=%u usage=%s addr=0x%012" PRIx64
			     " stride=%u records=%u format=%u\n",
			     i, buffer.source, buffer.written ? "read-write" : "read-only", r.Base48(),
			     r.Stride(), r.NumRecords(), r.RawFormat());
		}
		for (uint32_t i = 0; i < program.info.images.size(); i++) {
			const auto& image = program.info.images[i];
			const auto  r     = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
			const auto  max_mip = image.r128 ? r.LastLevel() : r.MaxMip();
			LOGF("  CS texture[%u]: source=%u usage=%s sampled=%s addr=0x%010" PRIx64
			     " type=%u fmt=%u extent=%ux%u depth=%u levels=%u tile=%u\n",
			     i, image.source, image.written ? "read-write" : "read-only",
			     image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled
			         ? "true"
			         : "false",
			     r.Base40(), static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Format()),
			     static_cast<uint32_t>(r.Width5()) + 1u, static_cast<uint32_t>(r.Height5()) + 1u,
			     static_cast<uint32_t>(r.Depth()) + 1u,
			     r.Type() == Prospero::ImageType::kColor2DMsaa ||
			             r.Type() == Prospero::ImageType::kColor2DMsaaArray
			         ? 1u
			         : static_cast<uint32_t>(max_mip) + 1u,
			     static_cast<uint32_t>(r.TileMode()));
		}
		for (uint32_t i = 0; i < program.info.samplers.size(); i++) {
			const auto r = DecodeNativeDescriptor<ShaderSamplerResource>(
			    resources.samplers[program.info.samplers[i].snapshot_index]);
			LOGF("  CS sampler[%u]: source=%u clamp=%u/%u/%u filter=%u/%u/%u mip=%u "
			     "lod=%u-%u bias=%d\n",
			     i, program.info.samplers[i].source, static_cast<uint32_t>(r.ClampX()),
			     static_cast<uint32_t>(r.ClampY()), static_cast<uint32_t>(r.ClampZ()),
			     static_cast<uint32_t>(r.XyMagFilter()), static_cast<uint32_t>(r.XyMinFilter()),
			     static_cast<uint32_t>(r.ZFilter()), static_cast<uint32_t>(r.MipFilter()),
			     static_cast<uint32_t>(r.MinLod()), static_cast<uint32_t>(r.MaxLod()),
			     static_cast<int32_t>(r.LodBias()));
		}
	}

	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	std::optional<GpuMarkers::Mark> mark(std::in_place, vk_buffer, "dispatch",
	                                     GpuMarkers::Shaders {program.shader_hash});
	constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
	const uint64_t     group_threads = uint64_t {std::max(input_info.threads_num[0], 1u)} *
	                                   std::max(input_info.threads_num[1], 1u) *
	                                   std::max(input_info.threads_num[2], 1u);
	if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
	    group_threads <= input_info.wave_size && !input_info.lds_storage) {
		// A single guest wave per group can run in launch order without a device-wide
		// spinlock. Keep the guest workgroup IDs when splitting the dispatch.
		for (uint32_t z = start[2]; z < thread_group_z; ++z) {
			for (uint32_t y = start[1]; y < thread_group_y; ++y) {
				for (uint32_t x = start[0]; x < thread_group_x; ++x) {
					if (std::array {x, y, z} != start) {
						ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
					}
					vk_buffer.dispatchBase(x, y, z, 1, 1, 1);
				}
			}
		}
	} else if (input_info.dispatch_base) {
		vk_buffer.dispatchBase(start[0], start[1], start[2], thread_group_x - start[0],
		                       thread_group_y - start[1], thread_group_z - start[2]);
	} else {
		vk_buffer.dispatch(thread_group_x, thread_group_y, thread_group_z);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	PerfStats::Add(PerfStats::Counter::DispatchEmits, 1);
	mark.reset();

	// The removed host fence also ordered read-only dispatches before later writers. A chain
	// defers this barrier to the next command that is not a chained dispatch.
	if (chain_mode == 0) {
		ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
 if(pair.owner && pair_preparation->retain_output && CpPipeline::BackIdle() &&
    !Config::ReadbackStorageImagesEnabled() && !m_context.GetBufferCache().HasAsyncReadbacks()) {
  for(const auto& binding:bindings.images) {
   if(binding.image_id && binding.desc.info.data==pair.consumer_image.data && binding.desc.type==TextureCache::BindingType::Storage) {
    pair.producer_image=binding.image_id;
    break;
   }
  }
  if(pair.producer_image && m_context.GetCommandScheduler().NoPrivateCallbacksGuest() && ResidentGuestComputeImageCurrent(pair,/*retain_handle=*/true)) {
   m_resident_compute_pair=std::move(pair);
   (void)resource_scope.release();
   resource_owner.reset();
  }
 }
 if(indirect_group) {
  // The detached writers alone survive cleanup. Uncompressed keys were verified before binding.
  if(m_context.HasRetainedGuestImages() || m_context.RetainGuestComputeImages(group.images)) resource_owner.reset();
  else resource_writes=std::move(group.writes);
 }
 if(resident_consumer) PublishResidentGuestComputePair(/*consumed=*/true,retain_consumer);
 if(resource_owner) {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchPublishNs,PerfStats::t_profile_guest_dispatch_scope);
  if(carry_borrowed && overwrite_borrowed) m_context.NoteRetainedGuestImageWrite();
  ImageId mip_image{};
  uint32_t mip_level=0;
  if(owned_cpu && !owned_cpu->has_address_writes && borrowed.Empty() && !indirect_group && !resident_consumer &&
     !pair.owner && !m_context.HasRetainedGuestImages() && !program.info.uses_dma && !program.info.uses_gds &&
     !program.info.uses_image_heap && resource_writes.size()==1 && resource_writes.front().image) {
   const auto& write=resource_writes.front();
   const TextureBinding* output=nullptr;
   for(size_t i=0;i<bindings.images.size();++i) {
    if(!program.info.images[i].written) continue;
    if(output) {
     output=nullptr;
     break;
    }
    output=&bindings.images[i];
   }
   if(output && output->image_id && output->image_view && output->mip_views.empty() &&
      output->desc.type==TextureCache::BindingType::Storage && output->desc.view_info.level_count==1 &&
      output->desc.view_info.base_layer==0 && output->desc.view_info.layer_count==1 &&
      output->desc.info.data==GuestRange{resource_owner->CanonicalAddress(write.address,write.size),write.size}) {
    mip_image=output->image_id;
    mip_level=output->desc.view_info.base_level;
   }
  }
  PublishGuestComputeResources(*resource_owner,resource_writes,true,/*allow_mirror=*/true,nullptr,
                               carry_borrowed ? GuestRange{} : borrowed,mip_image,mip_level);
  if(carry_borrowed && overwrite_borrowed)
   std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_OVERWRITE_CARRY bytes=%llu\n",static_cast<unsigned long long>(borrowed.size));
  if(!borrowed.Empty() && PerfStats::GuestComputeFlowEnabled()) {
   std::fprintf(stderr,"GUEST_COMPUTE_BORROW_PASS bytes=%llu\n",static_cast<unsigned long long>(borrowed.size));
   if(carry_borrowed || overwrite_borrowed)
    std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_%s bytes=%llu\n",carry_borrowed ? "CARRY" : "OVERWRITE",static_cast<unsigned long long>(borrowed.size));
  }
 }
 // DMA probe: collect this dispatch's faults now, owner or not, before the next batch.
 if(program.info.uses_dma && Common::GuestMemory::base!=0) {
  if(!owned_cpu) EXIT("GUEST_DMA_PROBE_REFUSED phase=no_snapshot\n");
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestDispatchDmaNs,PerfStats::t_profile_guest_dispatch_scope);
  m_context.GetBufferCache().ProbeGuestDmaFaults(owned_cpu->code->hash,GuestDmaKind(owned_cpu->plan));
 }
	ResetBindings();
	return LibKernel::Memory::DirectCpuStatus::Ready;
 } catch(const std::exception& exception) { resource_scope.reset();EXIT("GUEST_COMPUTE_REFUSED phase=owned_transaction exception=%s\n",exception.what()); }
 catch(...) {resource_scope.reset();EXIT("GUEST_COMPUTE_REFUSED phase=owned_transaction unknown_exception\n");}
}

// Indirect dispatches whose arguments are thread counts read them on the CPU, which waits when
// the GPU wrote them. GPU-written thread counts become group counts on the GPU instead. Default
// on; KYTY_DISPATCH_THREADS_GPU=0 restores the CPU read.
bool DispatchThreadsGpuEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_DISPATCH_THREADS_GPU");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// The direct path needs the thread counts on the CPU for a fill or metadata clear it replaces,
// LDS sized by the group count, descriptors counted by it, and ordered append split per group.
static bool ThreadCountsOnGpu(const ShaderComputeInputInfo& input, uint32_t mode,
                              TextureCache& cache) {
	using ShaderRecompiler::IR::DescriptorBindingKind;
	const auto& program   = *input.stage.program;
	const auto& resources = *input.stage.resources;
	if (resources.workgroup_counts ||
	    resources.uniform_fill.kind != ShaderRecompiler::IR::UniformFillKind::None ||
	    program.bindings.descriptor_counts[static_cast<size_t>(DescriptorBindingKind::SharedMemory)] != 0) {
		return false;
	}
	constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
	const uint64_t     group_threads = uint64_t {std::max(input.threads_num[0], 1u)} *
	                                   std::max(input.threads_num[1], 1u) *
	                                   std::max(input.threads_num[2], 1u);
	if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
	    group_threads <= input.wave_size && !input.lds_storage) {
		return false;
	}
	for (uint32_t i = 0; i < program.info.buffers.size() && i < resources.buffers.size(); i++) {
		if (program.info.buffers[i].written &&
		    cache.IsMeta(DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]).Base48())) {
			return false;
		}
	}
	return true;
}

void RenderExecutor::CreateDispatchThreadsPipeline() {
	if (m_threads_pipeline != nullptr) {
		return;
	}
	auto& graphics = m_context.GetGraphics();
	std::array<vk::DescriptorSetLayoutBinding, 3> bindings {};
	for (uint32_t i = 0; i < bindings.size(); ++i) {
		bindings[i] = {i, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute};
	}
	vk::DescriptorSetLayoutCreateInfo descriptor_info {};
	descriptor_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	descriptor_info.bindingCount = bindings.size();
	descriptor_info.pBindings    = bindings.data();
	RequireVulkanSuccess(graphics.device.createDescriptorSetLayout(
	                         &descriptor_info, nullptr, &m_threads_descriptor_layout),
	                     "create dispatch-threads descriptor layout");
	const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, 5 * sizeof(uint32_t)};
	vk::PipelineLayoutCreateInfo layout_info {};
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &m_threads_descriptor_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push;
	RequireVulkanSuccess(graphics.device.createPipelineLayout(&layout_info, nullptr,
	                                                          &m_threads_pipeline_layout),
	                     "create dispatch-threads pipeline layout");
	m_threads_pipeline = CreateComputePipeline(graphics.device, GPU_DISPATCH_THREADS_SPV,
	                                           m_threads_pipeline_layout,
	                                           "create dispatch-threads pipeline");
}

// Writes the group counts of thread-count arguments at `threads` into `groups`, and the thread
// counts into the program's shader data, then makes both visible to the dispatch.
void RenderExecutor::RecordDispatchGroups(vk::CommandBuffer vk_buffer,
                                          const ShaderComputeInputInfo& input,
                                          const PreparedBindings& bindings,
                                          vk::DescriptorBufferInfo threads,
                                          vk::DescriptorBufferInfo groups) {
	CreateDispatchThreadsPipeline();
	const auto& program  = *input.stage.program;
	const auto  data_dword = program.bindings.dispatch_thread_dword;
	const bool  has_data   = data_dword != ShaderRecompiler::IR::PushData::NoStart;
	EXIT_IF(has_data && (program.bindings.UsesPushData() || !bindings.shader_data_buffer.buffer));
	const auto align  = m_context.GetGraphics().StorageMinAlignment();
	const auto offset = threads.offset % align; // the arguments are only dword-aligned
	threads.offset -= offset;
	threads.range = offset + sizeof(vk::DispatchIndirectCommand);
	const std::array infos {threads, groups, has_data ? bindings.shader_data_buffer : groups};
	std::array<vk::WriteDescriptorSet, 3> writes {};
	for (uint32_t i = 0; i < writes.size(); ++i) {
		writes[i].dstBinding      = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
		writes[i].pBufferInfo     = &infos[i];
	}
	const std::array<uint32_t, 5> parameters {
	    std::max(input.threads_num[0], 1u), std::max(input.threads_num[1], 1u),
	    std::max(input.threads_num[2], 1u), static_cast<uint32_t>(offset / sizeof(uint32_t)),
	    has_data ? data_dword : ~0u};
	// The arguments' writers already made them visible to later commands (trailing barriers).
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, m_threads_pipeline);
	vk_buffer.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, m_threads_pipeline_layout, 0,
	                               writes);
	vk_buffer.pushConstants(m_threads_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
	                        sizeof(parameters), parameters.data());
	GpuMarkers::Mark(vk_buffer, "thread count conversion")->dispatch(1, 1, 1);
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
}

bool RenderExecutor::DispatchIndirect(CommandBuffer& buffer,
                                      uint64_t args_addr, uint32_t mode, bool async_compute) {
	PerfStats::ScopedTimer perf_timer(PerfStats::Counter::DispatchNs, PerfStats::Counter::DispatchCount);
	PerfStats::Add(PerfStats::Counter::DispatchIndirectEntries,1);
	PerfStats::GuestDispatchProfileScope guest_dispatch_profile;
	PerfStats::NoteWork();
	CpSplitProf::ItemScope split_item(CpSplitProf::ItemKind::Dispatch);
	const bool threads = (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	EXIT_IF(buffer.IsInvalid() || args_addr == 0 || (args_addr & 3u) != 0 ||
	        (threads && !DispatchThreadsGpuEnabled()));
	m_context.GetCommandScheduler().StartOperation();
	RenderContextLock lock(m_context.GetMutex());
	vk::DispatchIndirectCommand args {};
	if (!m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(args)) &&
	    LibKernel::Memory::TryReadBacking(args_addr, &args, sizeof(args)) &&
	    (args.x == 0 || args.y == 0 || args.z == 0)) {
		return true;
	}
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return true;
	}
	const ImportShaderScope import_scope(m_context.GetBufferCache(), cs_regs.cs_regs.data_addr);
	NoteEmptyProgram(cs_regs.cs_regs.data_addr);
	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	input_info.dispatch_thread_dimensions = threads;
	if (threads) {
		// Unknown here: programs whose descriptors depend on them are refused below.
		std::ranges::fill(input_info.workgroup_counts, 1u);
	} else {
		input_info.indirect_args_address = args_addr;
	}
	m_context.GetImageHeap().BeginDraw();
	bool found_program = false;
	{
		CpSplitProf::LookupScope lookup;
		found_program = static_cast<bool>(
		    m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info, threads));
	}
	if (!found_program) return true;
	if (threads && !ThreadCountsOnGpu(input_info, mode, m_context.GetTextureCache())) return false;
	buffer.EndRendering();
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	FindBuffers(std::span {&descriptor_stage, 1u});
	const auto& program = *input_info.stage.program;
	if (program.info.uses_dma) {
		static std::atomic<uint32_t> bda_logs {0};
		if (m_context.GetBufferCache().ImportShader() != 0 && bda_logs.fetch_add(1) < 16) {
			LOGF("BufferCache: KYTY_MEM_IMPORT shader 0x%016" PRIx64 " also reads by device address\n",
			     m_context.GetBufferCache().ImportShader());
		}
		m_context.PrepareBda();
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	BindSharedMemory(m_context, input_info, bindings, threads ? 0 : args_addr);
	if (program.info.uses_image_heap) {
		PerfStats::ScopedTimer heap_timer(PerfStats::Counter::BindHeapNs, PerfStats::BindProfEnabled());
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	// Acquiring arguments can merge cache buffers; finalize shader bindings afterward.
	std::optional<BufferCache::UploadBatch> upload_batch;
	upload_batch.emplace(m_context.GetBufferCache(), true);
	std::optional<LateRead::Scope> late_read;
	late_read.emplace(LateRead::Site::Indirect);
	const auto [args_buffer, args_offset] = m_context.GetBufferCache().ObtainBuffer(
	    args_addr, sizeof(vk::DispatchIndirectCommand), false);
	late_read.reset();
	EXIT_IF((args_offset & 3u) != 0);
	RebindBuffers(bindings);
	upload_batch.reset();
	vk::Buffer indirect_buffer = args_buffer->Handle();
	uint64_t   indirect_offset = args_offset;
	if (threads) {
		auto&                         stream = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		constexpr std::array<uint32_t, 4> no_groups {};
		indirect_buffer = stream.Handle();
		indirect_offset = stream.Copy(no_groups.data(), sizeof(no_groups), 256);
		RecordDispatchGroups(buffer.Handle(), input_info, bindings,
		                     {args_buffer->Handle(), args_offset, sizeof(args)},
		                     {indirect_buffer, indirect_offset, sizeof(no_groups)});
	}
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	if (HasShaderBufferWrites(input_info.stage)) {
		CpSplitProf::NoteItemWrites();
	}
	const auto vk_buffer = buffer.Handle();
	const bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage) ||
	    std::any_of(program.info.images.begin(), program.info.images.end(), [](const auto& image) {
		    return image.written && image.resource_class ==
		                                ShaderRecompiler::IR::ImageResourceClass::Storage;
	    });
	if (has_storage_writes) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	if (DispatchChainMode() == 2) {
		DispatchChain::Add(DispatchChain::Counter::Indirect);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	GpuMarkers::Mark(vk_buffer, "indirect dispatch", {program.shader_hash})
	    ->dispatchIndirect(indirect_buffer, indirect_offset);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	PerfStats::Add(PerfStats::Counter::DispatchEmits, 1);
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	ResetBindings();
	return true;
}

} // namespace Libs::Graphics
