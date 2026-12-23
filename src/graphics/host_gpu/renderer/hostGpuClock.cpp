#include "graphics/host_gpu/renderer/hostGpuClock.h"

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/sync.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

// Packets recorded and not completed yet; past them a packet keeps its own clock.
constexpr uint32_t QUERY_COUNT = 16384;
// The two clocks drift apart by tens of ppm: a new pair every 10 ms keeps them within 1 us.
constexpr uint64_t CALIBRATION_INTERVAL = Sync::REFERENCE_CLOCK_FREQUENCY / 100;

bool HostGpuClockRequested() noexcept {
	static const bool requested = [] {
		const char* value = std::getenv("KYTY_GPU_CLOCK");
		return value != nullptr && std::strcmp(value, "host") == 0;
	}();
	return requested;
}

uint64_t DeviceToReferenceClock(uint64_t gpu, uint64_t gpu_base, uint64_t reference_base, uint64_t mask,
                                double reference_per_tick) noexcept {
	const auto forward = (gpu - gpu_base) & mask;
	if (forward <= (mask >> 1u)) {
		return reference_base + static_cast<uint64_t>(static_cast<double>(forward) * reference_per_tick);
	}
	const auto back = static_cast<uint64_t>(static_cast<double>((gpu_base - gpu) & mask) * reference_per_tick);
	return reference_base - std::min(back, reference_base);
}

HostGpuClock::HostGpuClock(GraphicContext& graphics): m_graphics(graphics) {
	if (!graphics.host_gpu_clock_enabled) {
		return;
	}
	uint32_t count = 0;
	graphics.physical_device.getQueueFamilyProperties(&count, nullptr);
	std::vector<vk::QueueFamilyProperties> families(count);
	graphics.physical_device.getQueueFamilyProperties(&count, families.data());
	const auto bits = graphics.queue_family < count ? families[graphics.queue_family].timestampValidBits : 0u;
	// The device has the KHR or the EXT entry point, whichever extension it enabled.
	m_calibrated = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetCalibratedTimestampsKHR != nullptr
	                   ? VULKAN_HPP_DEFAULT_DISPATCHER.vkGetCalibratedTimestampsKHR
	                   : VULKAN_HPP_DEFAULT_DISPATCHER.vkGetCalibratedTimestampsEXT;
	m_mask               = bits >= 64 ? ~uint64_t {0} : (uint64_t {1} << bits) - 1;
	m_reference_per_tick = static_cast<double>(graphics.physical_device_properties.limits.timestampPeriod) *
	                       static_cast<double>(Sync::REFERENCE_CLOCK_FREQUENCY) / 1e9;
	if (bits == 0 || m_calibrated == nullptr || !Calibrate(Sync::ReadReferenceClock())) {
		std::printf("GPU: KYTY_GPU_CLOCK=host unavailable on this queue; the guest keeps the packet clock.\n");
		return;
	}
	const vk::QueryPoolCreateInfo info {.queryType = vk::QueryType::eTimestamp, .queryCount = QUERY_COUNT};
	RequireVulkanSuccess(graphics.device.createQueryPool(&info, nullptr, &m_pool), "vkCreateQueryPool");
	graphics.device.resetQueryPool(m_pool, 0, QUERY_COUNT);
}

HostGpuClock::~HostGpuClock() {
	if (m_pool) {
		m_graphics.device.destroyQueryPool(m_pool, nullptr);
	}
}

std::optional<uint32_t> HostGpuClock::Record(vk::CommandBuffer command) {
	const auto head = m_head.load(std::memory_order_relaxed);
	if (m_pool == nullptr || head - m_tail.load(std::memory_order_acquire) >= QUERY_COUNT) {
		return std::nullopt;
	}
	const auto query = static_cast<uint32_t>(head % QUERY_COUNT);
	command.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, m_pool, query);
	m_head.store(head + 1, std::memory_order_relaxed);
	return query;
}

uint64_t HostGpuClock::Resolve(std::optional<uint32_t> query, uint64_t packet_clock) {
	const auto now   = Sync::ReadReferenceClock();
	auto       value = packet_clock;
	if (query.has_value()) {
		uint64_t   gpu    = 0;
		const auto result = m_graphics.device.getQueryPoolResults(m_pool, *query, 1, sizeof(gpu), &gpu, sizeof(gpu),
		                                                          vk::QueryResultFlagBits::e64);
		m_graphics.device.resetQueryPool(m_pool, *query, 1);
		m_tail.fetch_add(1, std::memory_order_release);
		if (result == vk::Result::eSuccess && Calibrate(now)) {
			value = DeviceToReferenceClock(gpu, m_gpu_base, m_reference_base, m_mask, m_reference_per_tick);
		}
	}
	m_last = std::max(m_last, std::min(value, now));
	return m_last;
}

bool HostGpuClock::Calibrate(uint64_t now) {
	if (m_reference_base != 0 && now - m_reference_base < CALIBRATION_INTERVAL) {
		return true;
	}
	VkCalibratedTimestampInfoKHR info {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr,
	                                   VK_TIME_DOMAIN_DEVICE_KHR};
	uint64_t gpu       = 0;
	uint64_t deviation = 0;
	if (m_calibrated(m_graphics.device, 1, &info, &gpu, &deviation) != VK_SUCCESS) {
		return false;
	}
	m_gpu_base       = gpu;
	m_reference_base = Sync::ReadReferenceClock();
	return true;
}

} // namespace Libs::Graphics
