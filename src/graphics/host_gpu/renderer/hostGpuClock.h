#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTGPUCLOCK_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTGPUCLOCK_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <atomic>
#include <cstdint>
#include <optional>

namespace Libs::Graphics {

struct GraphicContext;

// KYTY_GPU_CLOCK=host (default: the reference clock read with the packet): the GPU timestamps the
// guest asks for (RELEASE_MEM data_sel 3, COPY_DATA of the reference clock) hold the time the host
// GPU finished the work recorded before the packet. A game that sizes its rendering from them then
// sees the load of the host GPU, so its image changes. Needs KYTY_EOP_AT_GPU=1 (set with it), whose
// completion operation delivers the value; nothing waits for it.
[[nodiscard]] bool HostGpuClockRequested() noexcept;

// `gpu` (a device timestamp of the bits in `mask`) on the reference clock, from one pair of both
// clocks read together. `gpu` may be older or newer than the pair, by less than half the counter.
[[nodiscard]] uint64_t DeviceToReferenceClock(uint64_t gpu, uint64_t gpu_base, uint64_t reference_base,
                                              uint64_t mask, double reference_per_tick) noexcept;

// One timestamp query per packet, taken on the GPU thread and freed by the completion operations,
// both in packet order.
class HostGpuClock {
public:
	explicit HostGpuClock(GraphicContext& graphics);
	~HostGpuClock();
	KYTY_CLASS_NO_COPY(HostGpuClock);

	[[nodiscard]] bool Enabled() const noexcept { return m_pool != nullptr; }
	// GPU thread: records the timestamp; nothing when every query is pending.
	[[nodiscard]] std::optional<uint32_t> Record(vk::CommandBuffer command);
	// Completion operation of the packet: its time, or `packet_clock` without a query. Never
	// before the value of an earlier packet nor after the reference clock now.
	[[nodiscard]] uint64_t Resolve(std::optional<uint32_t> query, uint64_t packet_clock);

private:
	[[nodiscard]] bool Calibrate(uint64_t now);

	GraphicContext&                  m_graphics;
	vk::QueryPool                    m_pool                 = nullptr;
	PFN_vkGetCalibratedTimestampsKHR m_calibrated           = nullptr;
	uint64_t                         m_mask                 = 0;
	double                           m_reference_per_tick   = 0.0;
	std::atomic<uint64_t>            m_head                 = 0; // GPU thread
	std::atomic<uint64_t>            m_tail                 = 0; // completion operations
	uint64_t                         m_gpu_base             = 0;
	uint64_t                         m_reference_base       = 0;
	uint64_t                         m_last                 = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_HOSTGPUCLOCK_H_
