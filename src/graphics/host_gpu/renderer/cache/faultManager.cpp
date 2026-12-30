#include <chrono>
#include "graphics/host_gpu/renderer/cache/faultManager.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "gpu_tiler_shaders/fault_buffer_process_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/gpuMarkers.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>

namespace Libs::Graphics {

namespace {

constexpr size_t MaxPageFaults    = 1024;
constexpr size_t PageFaultAreaSize = MaxPageFaults * sizeof(uint64_t);

} // namespace

const char* GuestDmaProbeFaultRefusal(uint32_t count) noexcept {
	// fault_buffer_process.comp stores entries 1..MaxPageFaults-1 but keeps counting past them.
	return count >= MaxPageFaults ? "fault_overflow" : nullptr;
}

FaultManager::FaultManager(GraphicContext& graphics, CommandScheduler& scheduler,
                           BufferCache& buffer_cache)
    : m_graphics(graphics), m_scheduler(scheduler), m_buffer_cache(buffer_cache),
      m_fault_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 0, AllFlags,
                     BufferCache::CACHING_NUMPAGES / 8),
      m_download_buffer(graphics, scheduler, MemoryUsage::Download, 0, AllFlags,
                        MaxPendingFaults * PageFaultAreaSize) {
	SetVulkanObjectNameF(m_graphics.device, m_fault_buffer.Handle(), "Fault Buffer");

	const vk::DescriptorSetLayoutBinding bindings[] {
	    {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
	    {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
	};
	vk::DescriptorSetLayoutCreateInfo layout_info {};
	layout_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	layout_info.bindingCount = std::size(bindings);
	layout_info.pBindings    = bindings;
	RequireVulkanSuccess(
	    m_graphics.device.createDescriptorSetLayout(&layout_info, nullptr,
	                                                &m_fault_process_desc_layout),
	    "create fault-buffer descriptor layout");

	vk::PipelineLayoutCreateInfo pipeline_layout_info {};
	pipeline_layout_info.setLayoutCount = 1;
	pipeline_layout_info.pSetLayouts    = &m_fault_process_desc_layout;
	RequireVulkanSuccess(
	    m_graphics.device.createPipelineLayout(&pipeline_layout_info, nullptr,
	                                           &m_fault_process_pipeline_layout),
	    "create fault-buffer pipeline layout");

	m_fault_process_pipeline =
	    CreateComputePipeline(m_graphics.device, FAULT_BUFFER_PROCESS_SPV,
		                      m_fault_process_pipeline_layout, "create fault-buffer pipeline");
	SetVulkanObjectNameF(m_graphics.device, m_fault_process_pipeline, "Fault Buffer Parser");
}

FaultManager::~FaultManager() {
	m_graphics.device.destroyPipeline(m_fault_process_pipeline, nullptr);
	m_graphics.device.destroyPipelineLayout(m_fault_process_pipeline_layout, nullptr);
	m_graphics.device.destroyDescriptorSetLayout(m_fault_process_desc_layout, nullptr);
}

uint8_t* FaultManager::RecordCollection() {
	if (const auto wait_tick = m_fault_areas[m_current_area]; wait_tick != 0) {
		m_scheduler.Wait(wait_tick);
		m_scheduler.PopPendingOperations();
	}

	const auto offset = m_current_area * PageFaultAreaSize;
	auto*      mapped = m_download_buffer.Mapped().data() + offset;
	std::memset(mapped, 0, PageFaultAreaSize);
	m_download_buffer.Flush(offset, PageFaultAreaSize);

	vk::BufferMemoryBarrier2 pre_barrier {};
	pre_barrier.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
	pre_barrier.srcAccessMask = vk::AccessFlagBits2::eShaderWrite;
	pre_barrier.dstStageMask  = vk::PipelineStageFlagBits2::eComputeShader;
	pre_barrier.dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
	pre_barrier.buffer        = m_fault_buffer.Handle();
	pre_barrier.offset        = 0;
	pre_barrier.size           = m_fault_buffer.Size();
	std::array post_barriers {pre_barrier, pre_barrier};
	post_barriers[0].srcStageMask  = vk::PipelineStageFlagBits2::eComputeShader;
	post_barriers[0].dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
	post_barriers[1].srcStageMask  = vk::PipelineStageFlagBits2::eComputeShader;
	post_barriers[1].dstStageMask  = vk::PipelineStageFlagBits2::eHost;
	post_barriers[1].dstAccessMask = vk::AccessFlagBits2::eHostRead;
	post_barriers[1].buffer        = m_download_buffer.Handle();
	post_barriers[1].offset        = offset;
	post_barriers[1].size          = PageFaultAreaSize;

	const vk::DescriptorBufferInfo infos[] {
	    {m_fault_buffer.Handle(), 0, m_fault_buffer.Size()},
	    {m_download_buffer.Handle(), offset, PageFaultAreaSize},
	};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	for (uint32_t index = 0; index < writes.size(); ++index) {
		writes[index].dstBinding      = index;
		writes[index].descriptorCount = 1;
		writes[index].descriptorType  = vk::DescriptorType::eStorageBuffer;
		writes[index].pBufferInfo     = &infos[index];
	}

	m_scheduler.EndRendering();
	auto command = m_scheduler.Current().Handle();
	vk::DependencyInfo dependency {};
	dependency.dependencyFlags          = vk::DependencyFlagBits::eByRegion;
	dependency.bufferMemoryBarrierCount = 1;
	dependency.pBufferMemoryBarriers    = &pre_barrier;
	command.pipelineBarrier2(dependency);
	command.bindPipeline(vk::PipelineBindPoint::eCompute, m_fault_process_pipeline);
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,
	                             m_fault_process_pipeline_layout, 0, writes);
	const auto num_threads    = BufferCache::CACHING_NUMPAGES / 128; // Four words per invocation.
	const auto num_workgroups = (num_threads + 63) / 64;
	GpuMarkers::Mark(command, "fault buffer scan")->dispatch(static_cast<uint32_t>(num_workgroups), 1, 1);
	dependency.bufferMemoryBarrierCount = static_cast<uint32_t>(post_barriers.size());
	dependency.pBufferMemoryBarriers    = post_barriers.data();
	command.pipelineBarrier2(dependency);
	return mapped;
}

void FaultManager::ProcessFaultBuffer() {
	const auto offset = m_current_area * PageFaultAreaSize;
	auto*      mapped = RecordCollection();
	const auto area = m_current_area;
	m_scheduler.DeferOperation([this, mapped, offset, area] {
		m_download_buffer.Invalidate(offset, PageFaultAreaSize);
		RangeSet    fault_ranges;
		const auto* faults = std::bit_cast<const uint64_t*>(mapped);
		// An overflowing scan keeps counting past the MaxPageFaults - 1 records the area holds.
		const auto count = std::min<uint64_t>(faults[0], MaxPageFaults - 1);
		for (uint32_t index = 1; index <= count; ++index) {
			const auto address = BufferCache::GuestAddress(faults[index]);
			fault_ranges.Add(address, BufferCache::CACHING_PAGESIZE);
			LOGF("Accessed non-GPU cached memory at 0x%016" PRIx64 "\n", address);
		}
		fault_ranges.ForEach([this](uint64_t start, uint64_t end) {
			EXIT_IF(end - start > std::numeric_limits<uint32_t>::max());
			m_buffer_cache.FindBdaBuffer(start, end - start);
		});
		m_fault_areas[area] = 0;
	});

	m_fault_areas[m_current_area++] = m_scheduler.CurrentTick();
	m_current_area %= MaxPendingFaults;
}

void FaultManager::ProbeGuestFaults(uint64_t hash, const char* kind) {
	const auto offset = m_current_area * PageFaultAreaSize;
	const auto* mapped = RecordCollection();
	// Bounded like the scope retire wait: a submission that never retires stops here, named.
	const auto tick = m_scheduler.CurrentTick();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	m_scheduler.Flush();
	if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestDmaProbeSubmits, 1);
	if (!m_scheduler.GetMasterSemaphore().WaitUntil(tick, deadline)) {
		EXIT("GUEST_DMA_PROBE_REFUSED phase=collect_timeout hash=%016" PRIx64 " kind=%s tick=%" PRIu64 "\n", hash, kind, tick);
	}
	m_download_buffer.Invalidate(offset, PageFaultAreaSize);
	const auto* faults = std::bit_cast<const uint64_t*>(mapped);
	const auto  count  = static_cast<uint32_t>(faults[0]);
	if (const char* why = GuestDmaProbeFaultRefusal(count)) {
		EXIT("GUEST_DMA_PROBE_REFUSED phase=%s hash=%016" PRIx64 " kind=%s count=%u\n", why, hash, kind, count);
	}
	static std::atomic<uint32_t> fault_lines {0}, total_lines {0};
	for (uint32_t index = 1; index <= count; ++index) {
		if (fault_lines.fetch_add(1, std::memory_order_relaxed) >= 64) break;
		std::fprintf(stderr, "GUEST_DMA_PROBE_FAULT hash=%016" PRIx64 " page=0x%016" PRIx64 " kind=%s\n", hash,
		             BufferCache::GuestAddress(faults[index]), kind);
	}
	if (total_lines.fetch_add(1, std::memory_order_relaxed) < 64) {
		std::fprintf(stderr, "GUEST_DMA_PROBE_TOTAL hash=%016" PRIx64 " kind=%s faults=%u\n", hash, kind, count);
	}
}

} // namespace Libs::Graphics
