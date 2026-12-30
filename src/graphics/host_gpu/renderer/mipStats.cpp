#include "graphics/host_gpu/renderer/mipStats.h"

#include "common/onceValue.h"
#include "graphics/host_gpu/renderer/mipStatsPolicy.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace Libs::Graphics::MipStats {

namespace {

constexpr uint32_t HeaderSize = 64;

std::atomic_bool g_reporting {false};
Samples          g_samples;
// Reports are made on the GPU threads, files are read on guest threads.
std::mutex g_mutex;
Policy     g_policy;

} // namespace

bool Enabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	return static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_MIP_STATS_RELIEF");
		return value == nullptr || *value == '\0' || std::strcmp(value, "0") != 0;
	}));
}

bool Reporting() noexcept {
	return g_reporting.load(std::memory_order_relaxed);
}

void Mark(uint32_t id, uint64_t address, uint32_t base_level, uint32_t min_lod) noexcept {
	g_samples.Mark(id, address, base_level, min_lod);
}

void MarkHeap(uint32_t id) noexcept {
	g_samples.MarkHeap(id);
}

void Report(void* dst, uint32_t size, bool reset) {
	if (dst == nullptr || size == 0) {
		return;
	}
	std::memset(dst, 0, size);
	if (size < sizeof(uint32_t)) {
		return;
	}
	*static_cast<uint32_t*>(dst) = 1;
	if (!Enabled()) {
		return;
	}
	g_reporting.store(true, std::memory_order_relaxed);
	const auto counters =
	    std::min<uint32_t>(size > HeaderSize ? (size - HeaderSize) / 8u : 0u, 256u);
	auto*            values = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(dst) + HeaderSize);
	const auto       now    = Policy::Time::clock::now();
	std::scoped_lock lock(g_mutex);
	g_policy.Report(g_samples, reset, now, {values, counters});
}

void NoteFileRead(uint64_t file_key, uint64_t offset, uint64_t destination, uint64_t size) {
	if (!Reporting()) {
		return;
	}
	const auto       now = Policy::Time::clock::now();
	std::scoped_lock lock(g_mutex);
	g_policy.NoteFileRead((file_key * 0x9E3779B97F4A7C15ull) ^ (offset * 0xC2B2AE3D27D4EB4Full),
	                      destination, size, now);
}

} // namespace Libs::Graphics::MipStats
