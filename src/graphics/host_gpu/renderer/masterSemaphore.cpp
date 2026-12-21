#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/adaptiveSpin.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/perfStats.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

namespace {

// A failure here almost always means the Vulkan device was lost (driver TDR, GPU hang recovery,
// crash) rather than anything KytyPS5 itself did wrong, but EXIT_NOT_IMPLEMENTED only logs the
// source expression, not the actual vk::Result, so there was previously no way to tell the two
// apart from a log. Report the real result before the forced exit.
void ReportSemaphoreFailure(const char* what, vk::Result result, uint64_t tick) {
	LOGF("MasterSemaphore::%s failed: %s (%d), tick=%" PRIu64 "\n", what,
	     vk::to_string(result).c_str(), static_cast<int>(result), tick);
	std::printf("MasterSemaphore::%s failed: %s (%d), tick=%" PRIu64 "\n", what,
	            vk::to_string(result).c_str(), static_cast<int>(result), tick);
	std::fflush(stdout);
}

// KYTY_GPU_WAIT_SPIN: 1 (default) polls the semaphore for at most 96 us before the blocking wait,
// whose wake-up alone can last longer than the rest of a short wait; 0 blocks at once.
bool SpinEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_GPU_WAIT_SPIN");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled && !PerfStats::AbOff("gpu_wait_spin");
}

} // namespace

MasterSemaphore::MasterSemaphore(GraphicContext& graphics): m_graphics(graphics) {
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = 0;

	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;

	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_semaphore);
	if (result != vk::Result::eSuccess) {
		ReportSemaphoreFailure("create", result, 0);
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_semaphore == nullptr);
}

MasterSemaphore::~MasterSemaphore() {
	m_graphics.device.destroySemaphore(m_semaphore, nullptr);
}

void MasterSemaphore::Refresh() {
	uint64_t   counter = 0;
	const auto result  = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
	m_graphics.ReportDeviceLost(result, "vkGetSemaphoreCounterValue");
	if (result != vk::Result::eSuccess) {
		// Vulkan does not guarantee *counter was written on failure, so it may still read 0 here
		// even when the GPU was well past tick 0. Report the last tick we actually confirmed
		// instead of the possibly-stale/garbage output parameter.
		ReportSemaphoreFailure("Refresh", result, m_gpu_tick.load(std::memory_order_acquire));
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	if (counter == UINT64_MAX) {
		// Some drivers set timeline semaphores to their maximum on a lost device: keep the last
		// real tick, so no wait passes falsely and the next one reports the loss.
		return;
	}

	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
	                                         std::memory_order_relaxed)) {
	}
}

void MasterSemaphore::Wait(uint64_t tick) {
	if (IsFree(tick)) {
		return;
	}
	Refresh();
	if (IsFree(tick)) {
		return;
	}

	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	const bool             gpu_thread = PerfStats::IsGpuThread();
	if (gpu_thread) {
		CpSplitProf::NoteSubmitOrWait();
		CpPipeline::Drain();
	}
	PerfStats::ScopedTimer perf_timer(
	    gpu_thread ? PerfStats::Counter::WaitGpuThreadNs : PerfStats::Counter::WaitOtherNs,
	    gpu_thread ? PerfStats::Counter::WaitGpuThreadCount : PerfStats::Counter::WaitOtherCount);
	if (SpinEnabled()) {
		thread_local AdaptiveSpin spin; // each thread waits for its own kind of work
		if (spin.Until([this, tick] {
			    Refresh();
			    return IsFree(tick);
		    })) {
			return;
		}
	}
	const bool completed = WaitTimeline(tick, UINT64_MAX);
	EXIT_IF(!completed);
}

bool MasterSemaphore::WaitUntil(uint64_t tick, std::chrono::steady_clock::time_point deadline) {
	Refresh();
	if (IsFree(tick)) {
		return true;
	}

	const auto now = std::chrono::steady_clock::now();
	if (now >= deadline) {
		return false;
	}
	const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
	return WaitTimeline(tick, static_cast<uint64_t>(remaining.count())) && IsFree(tick);
}

bool MasterSemaphore::WaitTimeline(uint64_t tick, uint64_t timeout_ns) {
	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;
	const auto result = m_graphics.device.waitSemaphores(&wait_info, timeout_ns);
	if (result == vk::Result::eTimeout && timeout_ns != UINT64_MAX) {
		return false;
	}
	m_graphics.ReportDeviceLost(result, "vkWaitSemaphores");
	if (result != vk::Result::eSuccess) {
		ReportSemaphoreFailure("Wait", result, tick);
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	Refresh();
	return true;
}

} // namespace Libs::Graphics
