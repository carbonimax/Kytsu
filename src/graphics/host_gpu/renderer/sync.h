#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SYNC_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SYNC_H_

#include "kernel/eventQueue.h"

#include <atomic>
#include <cstdint>

namespace Libs::Graphics {

class CommandBuffer;
class Buffer;
class RenderContext;

namespace Sync {

// The GPU side waits on host-only work (a pipeline created or waited for at draw or dispatch time).
// AgcDriverIsCaptureInProgress reports it, as for a GPU paused by a capture tool, so a game whose
// GPU-hang watchdog skips paused time does not stop on a long first-use compile.
inline std::atomic<uint32_t> g_host_stalls {0};
class ScopedHostStall {
public:
	ScopedHostStall() noexcept { g_host_stalls.fetch_add(1, std::memory_order_relaxed); }
	~ScopedHostStall() { g_host_stalls.fetch_sub(1, std::memory_order_relaxed); }
	ScopedHostStall(const ScopedHostStall&)            = delete;
	ScopedHostStall& operator=(const ScopedHostStall&) = delete;
};
// KYTY_HOST_STALL_AS_CAPTURE=0 disables the report.
[[nodiscard]] bool HostStallActive() noexcept;

// Ticks per second of the clock the guest GPU writes in its timestamps.
inline constexpr uint64_t REFERENCE_CLOCK_FREQUENCY = 100000000;

[[nodiscard]] bool     ScaleReferenceClock(uint64_t host_ticks, uint64_t host_frequency,
                                           uint64_t& value);
[[nodiscard]] uint64_t ReadReferenceClock();

[[nodiscard]] uint64_t PrepareVideoOutFlip(CommandBuffer& buffer, int handle, int index,
                                           int flip_mode, int64_t flip_arg);
int  AddEqEvent(RenderContext& renderer, LibKernel::EventQueue::KernelEqueue eq, int id,
                void* udata);
int  DeleteEqEvent(RenderContext& renderer, LibKernel::EventQueue::KernelEqueue eq, int id);
void ReadGds(const Buffer& gds, uint32_t* dst, uint32_t dw_offset, uint32_t dw_size);

} // namespace Sync
} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SYNC_H_
