#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "common/emulatorConfig.h"
#include "common/guestMemory.h"
#include "common/onceValue.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/guestStacks.h"
#include "graphics/shader/shaderPretranslate.h"
#include "graphics/host_gpu/memTrackProf.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/memory.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace Libs::Graphics::CmdRecord {
void Report(double seconds); // cmdRecord.h (KYTY_CP_RECORD_THREAD)
} // namespace Libs::Graphics::CmdRecord

namespace Libs::LibKernel::IoStats {
void Report(double seconds) noexcept; // kernel/ioStats.h
} // namespace Libs::LibKernel::IoStats

namespace Libs::Graphics::EopAtGpu {
void Report(double seconds); // graphicsRun.cpp (KYTY_EOP_AT_GPU)
} // namespace Libs::Graphics::EopAtGpu

namespace Libs::Graphics::VramStats {
void Report(double seconds); // vma.cpp (KYTY_VRAM_STATS)
} // namespace Libs::Graphics::VramStats

namespace Libs::Graphics::LateRead {
void Report(double seconds, uint64_t frames); // bufferCache.h (KYTY_LATE_READ_PROF, KYTY_WFAULT_DELAY_US)
} // namespace Libs::Graphics::LateRead

namespace Libs::Graphics::EagerReadback {
void Report(double seconds, uint64_t frames); // bufferCache.cpp (KYTY_EAGER_READBACK)
} // namespace Libs::Graphics::EagerReadback

namespace Libs::Graphics::PerfStats {

namespace {

constexpr auto ReportInterval = std::chrono::seconds(5);
constexpr auto CounterCount   = static_cast<size_t>(Counter::Count);

std::array<std::atomic<uint64_t>, CounterCount> g_counters {};
std::array<uint64_t, CounterCount>              g_reported {}; // GPU thread: sum of the reported windows.
thread_local bool                               g_gpu_thread = false;
const auto                                      g_epoch      = std::chrono::steady_clock::now();
std::atomic<int64_t>                            g_last_flip_arg {0};
std::atomic<uint64_t>                           g_recent_frame_us {0};
std::atomic<uint64_t>                           g_last_present_us {0};

struct SubmitSite {
	std::source_location origin;
	uint64_t count = 0;
	uint64_t locally_retired_empty = 0;
};

std::mutex g_submit_sites_mutex;
std::array<SubmitSite, 96> g_submit_sites {};
uint64_t g_submit_sites_overflow = 0;

struct RefClockLatency {
	uint64_t count = 0;
	uint64_t total_ns = 0;
	uint64_t max_ns = 0;
};

struct ExtentHistogram {
	struct Sample {
		uint32_t width = 0;
		uint32_t height = 0;
		uint64_t count = 0;
	};
	// shortcut: sizes after the first 64 distinct sizes go to overflow, expand if overflow is significant.
	std::array<Sample, 64> samples {};
	uint64_t overflow = 0;
};

std::mutex g_render_diagnostics_mutex;
std::array<RefClockLatency, 3> g_ref_clock_latency {};
std::array<ExtentHistogram, 3> g_extent_histograms {};

void ReportRenderDiagnostics(double seconds) {
	std::array<RefClockLatency, 3> clocks;
	std::array<ExtentHistogram, 3> extents;
	{
		const std::lock_guard lock(g_render_diagnostics_mutex);
		clocks = std::exchange(g_ref_clock_latency, {});
		extents = std::exchange(g_extent_histograms, {});
	}

	fmt::memory_buffer line;
	fmt::format_to(std::back_inserter(line), "PERF refclk {:.1f}s:", seconds);
	constexpr std::array clock_names {"immediate", "after_retire", "prefix"};
	for (size_t i = 0; i < clocks.size(); ++i) {
		const auto& clock = clocks[i];
		const double mean_us = clock.count ? double(clock.total_ns) / (1000.0 * clock.count) : 0.0;
		fmt::format_to(std::back_inserter(line), " {}={}/mean_us:{:.3f}/max_us:{:.3f}", clock_names[i], clock.count, mean_us, clock.max_ns / 1000.0);
	}
	std::printf("%.*s\n", static_cast<int>(line.size()), line.data());

	line.clear();
	fmt::format_to(std::back_inserter(line), "PERF viewport {:.1f}s:", seconds);
	constexpr std::array extent_names {"viewport", "scissor", "render_area"};
	for (size_t i = 0; i < extents.size(); ++i) {
		auto& histogram = extents[i];
		auto& samples = histogram.samples;
		std::partial_sort(samples.begin(), samples.begin() + 4, samples.end(), [](const auto& a, const auto& b) {
			return a.count > b.count;
		});
		fmt::format_to(std::back_inserter(line), " {}=[", extent_names[i]);
		for (const auto& sample: std::span(samples).first<4>()) {
			if (!sample.count) break;
			fmt::format_to(std::back_inserter(line), "{}{}x{}:{}", &sample == samples.data() ? "" : ",", sample.width, sample.height, sample.count);
		}
		fmt::format_to(std::back_inserter(line), "]/overflow:{}", histogram.overflow);
	}
	std::printf("%.*s\n", static_cast<int>(line.size()), line.data());
}

struct CpWaitSample {
	CpWaitReason reason;
	uint64_t ns = 0;
	uint64_t count = 0;
	uint64_t timeouts = 0;
};
thread_local std::array<CpWaitSample, 64> g_cp_blocked_waits;
uint64_t NowUs() noexcept {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
	                                 std::chrono::steady_clock::now() - g_epoch)
	                                 .count());
}

std::tm LocalNow() noexcept {
	const auto wall = std::time(nullptr);
	std::tm    local {};
#if defined(_WIN32)
	localtime_s(&local, &wall);
#else
	localtime_r(&wall, &local);
#endif
	return local;
}

} // namespace

void NoteRefClock(RefClockPath path, uint64_t latency_ns) noexcept {
	const std::lock_guard lock(g_render_diagnostics_mutex);
	auto& latency = g_ref_clock_latency[static_cast<size_t>(path)];
	++latency.count;
	latency.total_ns += latency_ns;
	latency.max_ns = std::max(latency.max_ns, latency_ns);
}

void NoteRenderExtent(RenderExtent kind, uint32_t width, uint32_t height) noexcept {
	const std::lock_guard lock(g_render_diagnostics_mutex);
	auto& histogram = g_extent_histograms[static_cast<size_t>(kind)];
	for (auto& sample: histogram.samples) {
		if (!sample.count || (sample.width == width && sample.height == height)) {
			sample.width = width;
			sample.height = height;
			++sample.count;
			return;
		}
	}
	++histogram.overflow;
}

void NoteCpBlockedWait(CpWaitReason reason, uint64_t ns, bool timed_out) noexcept {
	Add(Counter::CpBlockedWaitNs, ns);
	Add(Counter::CpBlockedWaitCount, 1);
	if (timed_out) Add(Counter::CpBlockedWaitTimeouts, 1);

	auto slot = std::find_if(g_cp_blocked_waits.begin(), g_cp_blocked_waits.end() - 1,
	                         [&](const CpWaitSample& sample) { return sample.count == 0 || sample.reason == reason; });
	if (slot == g_cp_blocked_waits.end() - 1) reason = {.stage = "overflow"};
	slot->reason = reason;
	slot->ns += ns;
	slot->count++;
	slot->timeouts += timed_out;
}

bool Enabled() noexcept {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_PERF_STATS");
		return value != nullptr && std::atoi(value) != 0;
	}));
	return enabled;
}


void GuestComputeFlow(char event, uint64_t physical, uint64_t size, unsigned detail, uint64_t context,
                      std::span<const uint32_t> words) noexcept {
	// shortcut: ordinary FEX loads/stores are invisible here; this stream bounds GPU reuse and never authorizes it.
	struct Entry {
		uint64_t generation, physical, size, context;
		std::array<uint32_t, 9> words;
		unsigned detail;
		char event;
	};
	static thread_local std::array<Entry, 16384> entries;
	static thread_local std::array<size_t, 1024> awaiting_cpu_use;
	static thread_local size_t used = 0, lost = 0, awaited = 0;
	static thread_local uint64_t previous_boundary_us = 0;
	Entry entry {LibKernel::Memory::VirtualRangesGeneration(), physical, size, context, {}, detail, event};
	// Nine words capture the complete sync packets and each bound texture descriptor with its layout.
	std::copy_n(words.begin(), std::min(words.size(), entry.words.size()), entry.words.begin());
	if (event != 'F') {
		// Most CPU preparations read PM4 or shader tables. Only the first intersecting preparation
		// can affect a publication's classification, so skip unrelated and later preparations.
		if (event == 'A') {
			const auto begin = awaiting_cpu_use.begin();
			const auto end = begin + awaited;
			const auto next = std::remove_if(begin, end, [&](size_t index) {
				const auto& written = entries[index];
				return written.generation == entry.generation && physical < written.physical + written.size &&
				       written.physical < physical + size;
			});
			if (next == end) return;
			awaited = static_cast<size_t>(next - begin);
		}
		if (used == entries.size()) {
			++lost;
			return;
		}
		if (event == 'W') {
			if (awaited < awaiting_cpu_use.size()) awaiting_cpu_use[awaited++] = used;
			else ++lost;
		}
		entries[used++] = entry;
		return;
	}
	const auto emit = [](const Entry& item) {
		if (item.event == 'X' || item.event == 'Q' || item.event == 'I') {
			const char* kind = item.event == 'I' ? "IMAGE" : "PM4";
			const auto& word = item.words;
			std::fprintf(stderr, "COMPUTE_%s %c %" PRIu64 " %" PRIx64 " %" PRIx64 " %u %" PRIx64
			                     " %08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
			             kind, item.event, item.generation, item.physical, item.size, item.detail, item.context,
			             word[0], word[1], word[2], word[3], word[4], word[5], word[6], word[7], word[8]);
			return;
		}
		std::fprintf(stderr, "COMPUTE_FLOW %c %" PRIu64 " %" PRIx64 " %" PRIx64 " %u\n",
		             item.event, item.generation, item.physical, item.size, item.detail);
	};
	// The AvPlayer events use the same clock. Timestamp before printing the buffered records.
	const auto boundary_us = NowUs();
	for (size_t i = 0; i < used; ++i) emit(entries[i]);
	if (lost) std::fprintf(stderr, "COMPUTE_FLOW_LOST %zu\n", lost);
	emit(entry);
	std::fprintf(stderr, "COMPUTE_FLOW_WINDOW from_us=%" PRIu64 " to_us=%" PRIu64 "\n",
	             previous_boundary_us, boundary_us);
	previous_boundary_us = boundary_us;
	used = lost = awaited = 0;
}

static int BindProfMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_BIND_PROF");
		return Enabled() && value != nullptr ? std::atoi(value) : 0;
	}));
	return mode;
}

bool BindProfEnabled() noexcept {
	const int mode = BindProfMode();
	return mode != 0 && (mode != 2 || CpPipeline::IsBackThread());
}

bool BackProfEnabled() noexcept {
	return BindProfMode() != 0 && CpPipeline::IsBackThread();
}

bool SrtProfEnabled() noexcept {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_SRT_PROF");
		return Enabled() && value != nullptr && std::atoi(value) != 0;
	}));
	return enabled;
}

bool BindMemoStatsEnabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_BIND_MEMO_STATS");
		return Enabled() && value != nullptr && std::atoi(value) != 0;
	}();
	return enabled && CpPipeline::IsBackThread();
}

bool TexIndexStatsEnabled() noexcept {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TEX_INDEX_STATS");
		return Enabled() && value != nullptr && std::atoi(value) != 0;
	}();
	return enabled;
}

void Add(Counter counter, uint64_t value) noexcept {
	if (Enabled()) {
		g_counters[static_cast<size_t>(counter)].fetch_add(value, std::memory_order_relaxed);
	}
}

void NoteDirectRefusal(DirectReadKind kind, DirectRefuse reason, const char* site, uint64_t address) noexcept {
	if (!Enabled()) return;
	Add(static_cast<Counter>(static_cast<uint32_t>(Counter::DirectRefuseFirst) + static_cast<uint32_t>(kind) * 9u + static_cast<uint32_t>(reason)), 1);
	const std::string_view where = site ? site : "";
	if (reason == DirectRefuse::Generation)
		Add(where == "generation.shared_try" ? Counter::DirectGenShared : where == "generation.virtual_try" ? Counter::DirectGenVirtual : Counter::DirectGenOther, 1);
	if (reason == DirectRefuse::Sole)
		Add(where == "sole.live_access" ? Counter::DirectSoleLive : where == "sole.pending_virtual" || where == "sole.pending_physical" ? Counter::DirectSolePending
		    : where == "sole.virtual_try" ? Counter::DirectSoleVirtual : where == "sole.physical_try" ? Counter::DirectSolePhysical : Counter::DirectSoleOther, 1);
	static constexpr std::array<const char*, 4> kinds {"code", "tables", "srt", "body"};
	static constexpr std::array<const char*, 9> reasons {"generation", "map", "tables", "sole", "clean", "fault", "torn", "changed", "other"};
	// At most 4 lines per kind and reason, 32 in all, so that the first causes at load do not hide the later ones.
	static std::array<std::atomic<uint32_t>, 36> per_cause {};
	static std::atomic<uint32_t>                 printed {0};
	if (per_cause[static_cast<size_t>(kind) * 9u + static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed) < 4 && printed.fetch_add(1, std::memory_order_relaxed) < 32)
		std::fprintf(stderr, "DIRECT_DRAW_REFUSAL kind=%s reason=%s site=%s address=%llx\n", kinds[static_cast<size_t>(kind)], reasons[static_cast<size_t>(reason)], site ? site : "none", static_cast<unsigned long long>(address));
}

uint64_t Total(Counter counter) noexcept {
	const auto index = static_cast<size_t>(counter);
	return g_reported[index] + g_counters[index].load(std::memory_order_relaxed);
}

void Max(Counter counter, uint64_t value) noexcept {
	if (!Enabled()) return;
	auto& slot = g_counters[static_cast<size_t>(counter)];
	for (auto current = slot.load(std::memory_order_relaxed); current < value && !slot.compare_exchange_weak(current, value, std::memory_order_relaxed);) {}
}

void NoteSubmitOrigin(std::source_location origin, bool locally_retired_empty) noexcept {
	if (!BindProfEnabled()) return;
	std::lock_guard lock(g_submit_sites_mutex);
	for (auto& site: g_submit_sites) {
		if (site.origin.line() == 0) {
			site = {origin, 1, locally_retired_empty ? 1u : 0u};
			return;
		}
		if (site.origin.line() == origin.line() && std::string_view(site.origin.file_name()) == origin.file_name()) {
			++site.count;
			site.locally_retired_empty += locally_retired_empty;
			return;
		}
	}
	++g_submit_sites_overflow;
}

void MarkGpuThread() noexcept {
	g_gpu_thread = true;
	MemTrackProf::SetThreadKind(MemTrackProf::ThreadKind::Gpu, "gpu");
	if (Enabled()) {
		ShaderRecompiler::IR::EnableWalkStats();
	}
}

bool IsGpuThread() noexcept {
	return g_gpu_thread;
}

void NoteGraphicsPipelineFeedback(bool driver_cache_hit, uint64_t duration_ns) noexcept {
	Add(driver_cache_hit ? Counter::GfxPipelineHits : Counter::GfxPipelineMisses, 1);
	Add(driver_cache_hit ? Counter::GfxPipelineHitNs : Counter::GfxPipelineMissNs, duration_ns);
}

void NoteTessPipeline(bool cache_miss, uint64_t duration_ns) noexcept {
	Add(Counter::TessPipelines, 1);
	if (cache_miss) {
		Add(Counter::TessPipelineMisses, 1);
		Add(Counter::TessPipelineMissNs, duration_ns);
	}
}

uint64_t SteadyUs() noexcept {
	return NowUs();
}

namespace {

struct CompileLog {
	std::mutex mutex;
	std::FILE* file = nullptr;
};

CompileLog& GetCompileLog() noexcept {
	static CompileLog* log = [] {
		auto*       l    = new CompileLog;
		const char* path = std::getenv("KYTY_COMPILE_LOG");
		if (path != nullptr && path[0] != '\0') {
			l->file = std::fopen(path, "w");
		}
		if (l->file != nullptr) {
			const auto local = LocalNow();
			std::fprintf(l->file, "# start %02d:%02d:%02d steady_us=%" PRIu64 "\n", local.tm_hour,
			             local.tm_min, local.tm_sec, NowUs());
			std::fflush(l->file);
		}
		return l;
	}();
	return *log;
}

} // namespace

bool CompileLogEnabled() noexcept {
	static const bool enabled = GetCompileLog().file != nullptr;
	return enabled;
}

void CompileLogLine(const char* format, ...) noexcept {
	auto& log = GetCompileLog();
	if (log.file == nullptr) {
		return;
	}
	std::va_list args;
	va_start(args, format);
	std::scoped_lock lock(log.mutex);
	std::vfprintf(log.file, format, args);
	std::fputc('\n', log.file);
	std::fflush(log.file);
	va_end(args);
}

void NoteFlipArg(int64_t arg) noexcept {
	g_last_flip_arg.store(arg, std::memory_order_relaxed);
}

uint64_t RecentFrameUs() noexcept {
	return g_recent_frame_us.load(std::memory_order_relaxed);
}

uint64_t SincePresentUs() noexcept {
	const auto last = g_last_present_us.load(std::memory_order_relaxed);
	return last != 0 ? NowUs() - last : 0;
}

namespace {
const uint32_t g_ab_period = [] {
	const char* value = std::getenv("KYTY_AB_PERIOD_FRAMES");
	return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
}();
std::atomic<uint32_t> g_ab_arm {0};
} // namespace

bool AbDrives(const char* flag) noexcept {
	// The answer per literal address, so that a long list costs hot callers no more than one name.
	static std::array<std::atomic<uint64_t>, 256> answers {};
	const auto key    = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(flag)) << 1u;
	auto&      answer = answers[(key >> 1u ^ key >> 9u) % answers.size()];
	const auto known  = answer.load(std::memory_order_relaxed);
	if ((known & ~uint64_t {1}) == key) {
		return (known & 1u) != 0;
	}
	static const std::string_view list = [] {
		const char* value = std::getenv("KYTY_AB_FLAG");
		if (value != nullptr) {
			std::printf("KYTY_AB_FLAG=%s\n", value);
		}
		return std::string_view(value != nullptr ? value : "");
	}();
	const bool driven = AbListNames(list, flag);
	answer.store(key | (driven ? 1u : 0u), std::memory_order_relaxed);
	return driven;
}

// The name first: both arms pay the same.
bool AbOff(const char* flag) noexcept {
	return g_ab_period != 0 && AbDrives(flag) && g_ab_arm.load(std::memory_order_relaxed) == 0;
}

bool AbArmOff() noexcept {
	return g_ab_period != 0 && g_ab_arm.load(std::memory_order_relaxed) == 0;
}

void NotePresentedFrame() noexcept {
	{
		// Smoothed presentation interval (1/8 of each new interval), always kept: the GPU thread reads
		// it (KYTY_CP_RECORD_MIN_FRAME_MS, KYTY_IDLE_SUBMIT_MIN_FRAME_MS). Presentation runs on one thread.
		static uint64_t last_us = 0;
		const auto      now_us  = NowUs();
		if (last_us != 0) {
			const auto interval = now_us - last_us;
			const auto recent   = g_recent_frame_us.load(std::memory_order_relaxed);
			g_recent_frame_us.store(recent == 0 ? interval : recent - recent / 8 + interval / 8,
			                        std::memory_order_relaxed);
			Add(interval < 41667   ? Counter::Frames33
			    : interval < 58333 ? Counter::Frames50
			    : interval < 75000 ? Counter::Frames67
			                       : Counter::FramesLong,
			    1);
		}
		last_us = now_us;
		g_last_present_us.store(now_us, std::memory_order_relaxed);
	}
	// The arm of this frame; the next one starts the following block when this one ends it.
	static uint64_t ab_frames = 0;
	const uint32_t  arm       = g_ab_arm.load(std::memory_order_relaxed);
	if (g_ab_period != 0) {
		constexpr uint32_t Pattern[4] = {0, 1, 1, 0};
		g_ab_arm.store(Pattern[(++ab_frames / g_ab_period) % 4], std::memory_order_relaxed);
	}
	static std::FILE* file = [] {
		const char* path = std::getenv("KYTY_FRAME_TIMES");
		if (path == nullptr || *path == '\0') {
			return static_cast<std::FILE*>(nullptr);
		}
		auto* record = std::fopen(path, "w");
		if (record != nullptr) {
			const auto local = LocalNow();
			std::fprintf(record, "# start %02d:%02d:%02d steady_us=%" PRIu64 "\n", local.tm_hour,
			             local.tm_min, local.tm_sec, NowUs());
		}
		return record;
	}();
	if (file == nullptr) {
		return;
	}
	const auto us = NowUs();
	const auto arg = g_last_flip_arg.load(std::memory_order_relaxed);
	if (g_ab_period != 0) {
		std::fprintf(file, "%" PRIu64 " %" PRId64 " %u\n", us, arg, arm);
	} else {
		std::fprintf(file, "%" PRIu64 " %" PRId64 "\n", us, arg);
	}
	std::fflush(file);
}

namespace {
std::atomic<const volatile uint32_t*> g_bounds_counters {nullptr};
} // namespace

void SetStorageBoundsCounters(const volatile uint32_t* counters) noexcept {
	g_bounds_counters.store(counters, std::memory_order_relaxed);
}

void MaybeReport(void (*before_report)(void*), void* context) noexcept {
	if (!Enabled()) {
		return;
	}
	static auto last = std::chrono::steady_clock::now();
	const auto  now  = std::chrono::steady_clock::now();
	if (now - last < ReportInterval) {
		return;
	}
	const double seconds = std::chrono::duration<double>(now - last).count();
	last                 = now;
	if (before_report != nullptr) before_report(context);
	std::array<uint64_t, CounterCount> v {};
	const auto active_count = static_cast<size_t>(Common::GuestMemory::cp_wake_release ? Counter::FlipMembersActivePhases : Counter::CpWakeReleasePrefixArms);
	for (size_t i = 0; i < active_count; i++) {
		v[i] = g_counters[i].exchange(0, std::memory_order_relaxed);
		g_reported[i] += v[i];
	}
	const auto   ms      = [&](Counter c) { return static_cast<double>(v[static_cast<size_t>(c)]) / 1e6; };
	const auto   n       = [&](Counter c) { return v[static_cast<size_t>(c)]; };
	const double wall_ms = seconds * 1000.0;
	const auto   local   = LocalNow();
	std::printf("PERF stats%02d:%02d:%02d %.1fs: fps=%.2f gpu_busy=%.0f%% draw=%.0fms(%" PRIu64
	            ") dispatch=%.0fms(%" PRIu64 ") programs=%.0fms(%" PRIu64 ") srt=%.0fms recompile=%.0fms(%" PRIu64
	            ") gfx_pipe=%.0fms(%" PRIu64 ",hit=%" PRIu64 "/%.0fms,miss=%" PRIu64 "/%.0fms) cs_pipe=%.0fms(%" PRIu64
	            ") wait_gpu_thread=%.0fms(%" PRIu64 ") wait_other=%.0fms(%" PRIu64 ") side_reads=%.0fms(%" PRIu64
	            ") submits=%.0f/s idle_submits=%.0f/s empty_dispatches=%" PRIu64 "\n",
	            local.tm_hour, local.tm_min, local.tm_sec, seconds,
	            static_cast<double>(n(Counter::Frames)) / seconds, 100.0 * ms(Counter::GpuBusyNs) / wall_ms,
	            ms(Counter::DrawNs), n(Counter::DrawCount), ms(Counter::DispatchNs), n(Counter::DispatchCount),
	            ms(Counter::ProgramNs), n(Counter::ProgramCount), ms(Counter::SrtNs), ms(Counter::RecompileNs),
	            n(Counter::RecompileCount), ms(Counter::GfxPipelineNs), n(Counter::GfxPipelineCount),
	            n(Counter::GfxPipelineHits), ms(Counter::GfxPipelineHitNs), n(Counter::GfxPipelineMisses),
	            ms(Counter::GfxPipelineMissNs), ms(Counter::CsPipelineNs), n(Counter::CsPipelineCount),
	            ms(Counter::WaitGpuThreadNs), n(Counter::WaitGpuThreadCount), ms(Counter::WaitOtherNs),
	            n(Counter::WaitOtherCount), ms(Counter::SideReadNs), n(Counter::SideReadCount),
	            static_cast<double>(n(Counter::Submits)) / seconds,
	            static_cast<double>(n(Counter::IdleSubmits)) / seconds, n(Counter::EmptyDispatches));
	if (n(Counter::FlipSlotWaits) != 0) {
		std::printf("PERF flipslot %.1fs: waits=%" PRIu64 " ran_commands=%" PRIu64 "\n", seconds,
		            n(Counter::FlipSlotWaits), n(Counter::FlipSlotCommands));
	}
	ReportRenderDiagnostics(seconds);
	std::printf("PERF cp_wait %.1fs: empty=%.3fms(%" PRIu64 ") blocked=%.3fms(%" PRIu64 ") timeouts=%" PRIu64 " retry_authority=%" PRIu64 " retry_mutation=%" PRIu64 " registry_retaken=%" PRIu64 " registry_retake_out=%" PRIu64 "\n",
	            seconds, ms(Counter::CpEmptyWaitNs), n(Counter::CpEmptyWaitCount), ms(Counter::CpBlockedWaitNs), n(Counter::CpBlockedWaitCount),
	            n(Counter::CpBlockedWaitTimeouts), n(Counter::CpRetryAuthority), n(Counter::CpRetryMutation),
	            n(Counter::CpRegistryRetaken), n(Counter::CpRegistryRetakeOut));
	if (Common::GuestMemory::DirectGuestBits() != 0)
		std::printf("PERF direct_guest %.1fs: flag=0x%x cx_served=%" PRIu64 " cx_fault=%" PRIu64 " cx_torn=%" PRIu64 " cx_mismatch=%" PRIu64 " cx_uncompared=%" PRIu64
		            " pm4_served=%" PRIu64 " pm4_fault=%" PRIu64 " pm4_torn=%" PRIu64 " pm4_mismatch=%" PRIu64 " pm4_uncompared=%" PRIu64
		            " code_served=%" PRIu64 " code_fault=%" PRIu64 " code_torn=%" PRIu64 " code_mismatch=%" PRIu64 " code_uncompared=%" PRIu64 " code_unretired=%" PRIu64 " code_retire_fallback=%" PRIu64 " code_sole_refused=%" PRIu64
		            " scalar=served:%" PRIu64 ",admitted:%" PRIu64 ",cached:%" PRIu64 " scalar_refused=fault:%" PRIu64 ",align:%" PRIu64 ",labels:%" PRIu64
		            ",publication:%" PRIu64 ",scope:%" PRIu64 ",import:%" PRIu64 ",dirty:%" PRIu64 ",busy:%" PRIu64 ",alias:%" PRIu64
		            " reads=wait:%" PRIu64 ",cond:%" PRIu64 ",refused:%" PRIu64 ",fault:%" PRIu64 ",mismatch:%" PRIu64 ",uncompared:%" PRIu64 " watch_load=%" PRIu64
		            " draw=served:%" PRIu64 ",pending:%" PRIu64 " draw_admit=context:%" PRIu64 ",publication:%" PRIu64 ",thread:%" PRIu64 ",recorder:%" PRIu64
		            ",import:%" PRIu64 ",operation:%" PRIu64 ",capture:%" PRIu64 ",callbacks:%" PRIu64 " draw_fallback=code:%" PRIu64 ",tables:%" PRIu64
		            ",route:%" PRIu64 ",srt:%" PRIu64 ",body:%" PRIu64 " draw_check=admitted:%" PRIu64 ",would:%" PRIu64 ",mismatch:%" PRIu64 ",uncompared:%" PRIu64 ",tables_mismatch:%" PRIu64 ",srt_mismatch:%" PRIu64 ",tables_compared:%" PRIu64 ",srt_compared:%" PRIu64 "\n",
		            seconds, Common::GuestMemory::DirectGuestBits(), n(Counter::DirectCxServed),
		            n(Counter::DirectCxFault), n(Counter::DirectCxTorn), n(Counter::DirectCxMismatch), n(Counter::DirectCxUncompared),
		            n(Counter::DirectPm4Served), n(Counter::DirectPm4Fault), n(Counter::DirectPm4Torn), n(Counter::DirectPm4Mismatch),
		            n(Counter::DirectPm4Uncompared), n(Counter::DirectCodeServed), n(Counter::DirectCodeFault), n(Counter::DirectCodeTorn),
		            n(Counter::DirectCodeMismatch), n(Counter::DirectCodeUncompared), n(Counter::DirectCodeUnretired),
		            n(Counter::DirectCodeRetireFallback), n(Counter::DirectCodeSoleRefused), n(Counter::DirectScalarServed), n(Counter::DirectScalarAdmitted),
		            n(Counter::DirectScalarCached), n(Counter::DirectScalarFault), n(Counter::DirectScalarAlign), n(Counter::DirectScalarLabels),
		            n(Counter::DirectScalarPublication), n(Counter::DirectScalarScope), n(Counter::DirectScalarImport), n(Counter::DirectScalarDirty),
		            n(Counter::DirectScalarBusy), n(Counter::DirectScalarAlias), n(Counter::DirectReadWaitServed), n(Counter::DirectReadCondServed),
		            n(Counter::DirectReadRefused), n(Counter::DirectReadFault), n(Counter::DirectReadMismatch), n(Counter::DirectReadUncompared),
		            n(Counter::WatchServedLoad), n(Counter::DirectDrawServed), n(Counter::DirectDrawPending), n(Counter::DirectDrawAdmitContext),
		            n(Counter::DirectDrawAdmitPublication), n(Counter::DirectDrawAdmitThread), n(Counter::DirectDrawAdmitRecorder), n(Counter::DirectDrawAdmitImport),
		            n(Counter::DirectDrawAdmitOperation), n(Counter::DirectDrawAdmitCapture), n(Counter::DirectDrawAdmitCallbacks), n(Counter::DirectDrawFallbackCode),
		            n(Counter::DirectDrawFallbackTables), n(Counter::DirectDrawFallbackRoute), n(Counter::DirectDrawFallbackSrt), n(Counter::DirectDrawFallbackBody),
		            n(Counter::DirectDrawCheckAdmitted), n(Counter::DirectDrawCheckWould), n(Counter::DirectDrawCheckMismatch), n(Counter::DirectDrawCheckUncompared),
		            n(Counter::DirectDrawCheckTablesMismatch), n(Counter::DirectDrawCheckSrtMismatch), n(Counter::DirectDrawCheckTablesCompared), n(Counter::DirectDrawCheckSrtCompared));
	if (n(Counter::FlipMembersHeaderViews) || n(Counter::FlipMembersHeaderPublication) || n(Counter::FlipMembersOutputViews) ||
	    n(Counter::FlipMembersFinal) || n(Counter::FlipMembersReuses))
		std::printf("PERF flip_members %.1fs: header_views=%" PRIu64 ",%.2fms header_publish=%" PRIu64
		            ",%.2fms output_views=%" PRIu64 ",%.2fms final=%" PRIu64 ",%.2fms reuses=%" PRIu64 " revalidations=%" PRIu64 "\n",
		            seconds, n(Counter::FlipMembersHeaderViews), ms(Counter::FlipMembersHeaderViewsNs),
		            n(Counter::FlipMembersHeaderPublication), ms(Counter::FlipMembersHeaderPublicationNs),
		            n(Counter::FlipMembersOutputViews), ms(Counter::FlipMembersOutputViewsNs),
		            n(Counter::FlipMembersFinal), ms(Counter::FlipMembersFinalNs),
		            n(Counter::FlipMembersReuses), n(Counter::FlipMembersRevalidations));
	if (n(Counter::HtileReuseFirstReads) || n(Counter::HtileReuseHits) || n(Counter::HtileReuseUnavailable) || n(Counter::HtileReuseRetry) ||
	    n(Counter::HtileReuseGeneration) || n(Counter::HtileReuseWriter) || n(Counter::HtileReuseAuthority) || n(Counter::HtileReuseBytes))
		std::printf("PERF htile_reuse %.1fs: first_reads=%" PRIu64 " reuses=%" PRIu64 " fallback=generation:%" PRIu64 ",writer:%" PRIu64
		            ",authority:%" PRIu64 ",bytes:%" PRIu64 ",unavailable:%" PRIu64 ",retry:%" PRIu64 " read_failed=%" PRIu64
		            " qualify=%.2fms copy=%.2fms decode=%.2fms\n",
		            seconds, n(Counter::HtileReuseFirstReads), n(Counter::HtileReuseHits), n(Counter::HtileReuseGeneration), n(Counter::HtileReuseWriter),
		            n(Counter::HtileReuseAuthority), n(Counter::HtileReuseBytes), n(Counter::HtileReuseUnavailable), n(Counter::HtileReuseRetry),
		            n(Counter::HtileReuseReadFailed), ms(Counter::HtileReuseQualifyNs), ms(Counter::HtileReuseCopyNs), ms(Counter::HtileReuseDecodeNs));
	if (Common::GuestMemory::DirectGuestPrefix())
		std::printf("PERF direct_cpmem %.1fs: prefix=served:%" PRIu64 ",admitted:%" PRIu64 ",words:%" PRIu64 ",order:%" PRIu64 ",dirty:%" PRIu64 ",view:%" PRIu64 ",fault:%" PRIu64 ",consumed:%" PRIu64
		            " write=served:%" PRIu64 ",admitted:%" PRIu64 ",words:%" PRIu64 ",order:%" PRIu64 ",dirty:%" PRIu64 ",view:%" PRIu64 ",fault:%" PRIu64 ",consumed:%" PRIu64
		            " acquire=skipped:%" PRIu64 ",writeback:%" PRIu64 ",admitted:%" PRIu64 ",refused:%" PRIu64 ",finish:%" PRIu64 "\n",
		            seconds, n(Counter::DirectPrefixServed), n(Counter::DirectPrefixAdmitted), n(Counter::DirectPrefixWords), n(Counter::DirectPrefixOrder),
		            n(Counter::DirectPrefixDirty), n(Counter::DirectPrefixView), n(Counter::DirectPrefixFault), n(Counter::DirectPrefixConsumed), n(Counter::DirectWriteServed),
		            n(Counter::DirectWriteAdmitted), n(Counter::DirectWriteWords), n(Counter::DirectWriteOrder), n(Counter::DirectWriteDirty),
		            n(Counter::DirectWriteView), n(Counter::DirectWriteFault), n(Counter::DirectWriteConsumed), n(Counter::DirectAcquireSkipped), n(Counter::DirectAcquireWriteback),
		            n(Counter::DirectAcquireAdmitted), n(Counter::DirectAcquireRefused), n(Counter::DirectAcquireFinish));
	std::printf("PERF entries %.1fs: dispatch_direct=ready:%" PRIu64 ",retry_mutation:%" PRIu64 ",invalid_range:%" PRIu64 ",access_denied:%" PRIu64
	            ",unsupported_domain:%" PRIu64 ",coherence_unavailable:%" PRIu64 ",retry_authority:%" PRIu64 " dispatch_indirect=%" PRIu64
	            " draw_body=true:%" PRIu64 ",false:%" PRIu64 " dispatch_packets=direct:%" PRIu64 ",indirect:%" PRIu64 " dispatch_emits=%" PRIu64 "\n",
	            seconds, n(Counter::DispatchDirectReady), n(Counter::DispatchDirectRetryMutation), n(Counter::DispatchDirectInvalidRange),
	            n(Counter::DispatchDirectAccessDenied), n(Counter::DispatchDirectUnsupportedDomain), n(Counter::DispatchDirectCoherenceUnavailable),
	            n(Counter::DispatchDirectRetryAuthority), n(Counter::DispatchIndirectEntries), n(Counter::DrawBodyTrue), n(Counter::DrawBodyFalse),
	            n(Counter::DispatchPacketsDirect), n(Counter::DispatchPacketsIndirect), n(Counter::DispatchEmits));
	std::printf("PERF native_biased %.1fs: flag=%u served=load:%" PRIu64 ",gpu_store:%" PRIu64 ",store:%" PRIu64 " scope_retries=%" PRIu64
	            " publish=fault:%" PRIu64 ",scope:%" PRIu64 ",scalar:%" PRIu64 ",alias_read:%" PRIu64 ",span:%" PRIu64 " refuse=fault:%" PRIu64 ",scope:%" PRIu64 ",scalar:%" PRIu64
	            ",alias_read:%" PRIu64 ",span:%" PRIu64 " guards=backing_read:%" PRIu64 ",registered_clean:%" PRIu64
	            ",raw_read:%" PRIu64 ",stale_copy:%" PRIu64 " refuse_cause=unordered:%" PRIu64 ",write_failed:%" PRIu64 ",overflow:%" PRIu64 " unwatched=%" PRIu64 "\n",
	            seconds, 0u, n(Counter::WatchServedLoad), n(Counter::WatchServedGpuStore),
	            n(Counter::WatchServedStore), n(Counter::NativeFaultScopeRetries), n(Counter::NativePublishFault), n(Counter::NativePublishScope),
	            n(Counter::NativePublishScalar), n(Counter::NativePublishAliasRead), n(Counter::NativePublishSpan), n(Counter::NativeRefuseFault), n(Counter::NativeRefuseScope),
	            n(Counter::NativeRefuseScalar), n(Counter::NativeRefuseAliasRead), n(Counter::NativeRefuseSpan), n(Counter::NativeGuardBackingRead), n(Counter::NativeGuardRegisteredClean),
	            n(Counter::NativeGuardRawRead), n(Counter::NativeGuardStaleCopy), n(Counter::NativeRefuseUnordered), n(Counter::NativeRefuseWriteFailed),
	            n(Counter::NativeRefuseOverflow), n(Counter::NativeUnwatchable));
	std::printf("PERF native_dispatch %.1fs: flag=%u route=native:%" PRIu64 ",direct_cpu:%" PRIu64 " fallback=indirect:%" PRIu64 ",resident:%" PRIu64
	            ",borrowed:%" PRIu64 ",pair:%" PRIu64 ",dma:%" PRIu64 ",retained:%" PRIu64 ",image:%" PRIu64 ",views:%" PRIu64 ",overflow:%" PRIu64 " retries=lease:%" PRIu64 ",capture:%" PRIu64 " drains=batch:%" PRIu64 ",%.1fms\n",
	            seconds, 0u, n(Counter::NativeDispatchRouteNative), n(Counter::NativeDispatchRouteDirectCpu),
	            n(Counter::NativeDispatchFallbackIndirect), n(Counter::NativeDispatchFallbackResident), n(Counter::NativeDispatchFallbackBorrowed),
	            n(Counter::NativeDispatchFallbackPair), n(Counter::NativeDispatchFallbackDma), n(Counter::NativeDispatchFallbackRetained),
	            n(Counter::NativeDispatchFallbackImage), n(Counter::NativeDispatchFallbackViews), n(Counter::NativeDispatchFallbackOverflow),
	            n(Counter::NativeFaultLeaseRetries), n(Counter::NativeCaptureRetries), n(Counter::NativeBatchDrains), double(n(Counter::NativeBatchDrainNs)) / 1e6);
	for (auto& sample: g_cp_blocked_waits) {
		if (sample.count == 0) break;
		const auto& reason = sample.reason;
		std::printf("PERF cp_blocked_wait stage=%.*s site=%.*s opcode=%d status=%d ns=%" PRIu64 " count=%" PRIu64 " timeouts=%" PRIu64 "\n",
		            int(reason.stage.size()), reason.stage.data(), int(reason.site.size()),
		            reason.site.empty() ? "" : reason.site.data(), reason.opcode, reason.status, sample.ns, sample.count, sample.timeouts);
		sample = {};
	}
	std::printf("PERF cp_pm4_read %.1fs: lease_reuses=%" PRIu64 "\n", seconds, n(Counter::CpPm4ReadLeaseReuses));
	std::printf("PERF cp_memory_wake %.1fs: signals=%" PRIu64 " ready_on_probe=%" PRIu64 " armed_sleeps=%" PRIu64 " armed_ns=%" PRIu64
	            " armed_timeouts=%" PRIu64
	            " wrm_armed_sleeps=%" PRIu64 " wrm_armed_ns=%" PRIu64 "\n",
	            seconds, n(Counter::CpMemoryWakeSignals), n(Counter::CpMemoryWakeReady), n(Counter::CpMemoryWakeSleeps),
	            n(Counter::CpMemoryWakeSleepNs), n(Counter::CpMemoryWakeTimeouts), n(Counter::CpMemoryWakeScalarSleeps),
	            n(Counter::CpMemoryWakeScalarNs));
	if (Common::GuestMemory::cp_wake_release) {
		const auto samples = n(Counter::CpWakeReleaseAfterSamples);
		std::printf("PERF cp_wake_release %.1fs: arms=pm4_prefix.transaction.operation_try:%" PRIu64
		            ",generation.shared_try:%" PRIu64 ",pm4_read.operation_try:%" PRIu64
		            " release_wakes=%" PRIu64 " deadline_expiries=%" PRIu64 " fallback_waits=%" PRIu64
		            " after_release_samples=%" PRIu64 " mean_after_release_us=%.2f",
		            seconds, n(Counter::CpWakeReleasePrefixArms), n(Counter::CpWakeReleaseGenerationArms), n(Counter::CpWakeReleaseReadArms),
		            n(Counter::CpWakeReleaseWakes), n(Counter::CpWakeReleaseDeadlines), n(Counter::CpWakeReleaseFallbackWaits), samples,
		            samples ? double(n(Counter::CpWakeReleaseAfterNs)) / (1000.0 * samples) : 0.0);
		// fallback_<class>=waits/ms/first waits/first ms; prefix_rearm=arms/wakes/expiries (rearmed prefix tickets).
		static constexpr const char* fallback_classes[] = {"prefix", "generation", "read", "mixed"};
		for (size_t i = 0; i < 4; ++i) {
			const auto c = [&](size_t k) { return static_cast<Counter>(static_cast<size_t>(Counter::CpWakeReleaseFallbackPrefixWaits) + 4 * i + k); };
			std::printf(" fallback_%s=%" PRIu64 "/%.3f/%" PRIu64 "/%.3f", fallback_classes[i], n(c(0)), ms(c(1)), n(c(2)), ms(c(3)));
		}
		std::printf(" prefix_rearm=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "\n", n(Counter::CpPrefixRearmArms), n(Counter::CpPrefixRearmWakes), n(Counter::CpPrefixRearmDeadlines));
	}
	LibKernel::Memory::ReportGHandoff(seconds);
	std::printf("PERF staging %.1fs: write=%.1fms bytes=%.1fMB copies=%" PRIu64 "\n", seconds,
	            ms(Counter::StagingWriteNs), static_cast<double>(n(Counter::StagingWriteBytes)) / 1048576.0,
	            n(Counter::StagingWriteCount));
	std::printf("PERF upload_sources %.1fs: buffers=%.1fMiB images=%.1fMiB guest_scope_images=%.1fMiB guest_stream=%.1fMiB(%" PRIu64 ") guest_mapped_read=%.1fMiB guest_imported_read=%.1fMiB guest_imported_image=%.1fMiB\n", seconds,
	            static_cast<double>(n(Counter::BufferSourceUploadBytes)) / 1048576.0,
	            static_cast<double>(n(Counter::ImageSourceUploadBytes)) / 1048576.0,
	            static_cast<double>(n(Counter::GuestScopeImageSourceUploadBytes)) / 1048576.0,
	            static_cast<double>(n(Counter::GuestBufferStreamBytes)) / 1048576.0,
	            n(Counter::GuestBufferStreamCopies),
	            static_cast<double>(n(Counter::GuestMappedReadUploadBytes)) / 1048576.0,
	            static_cast<double>(n(Counter::GuestImportedReadBytes)) / 1048576.0,
	            static_cast<double>(n(Counter::GuestImportedImageReadBytes)) / 1048576.0);
	std::printf("PERF uploadhead %.1fs: frames=%" PRIu64 " in_place_groups=%" PRIu64 " heads=%" PRIu64 " moved=%" PRIu64
	            " copies=%" PRIu64 " bytes=%.1fMiB touched=%" PRIu64 " unknown=%" PRIu64 " decide=%.2fms notes=%" PRIu64
	            " seen=%" PRIu64 " missed=%" PRIu64 "\n",
	            seconds, n(Counter::Frames), n(Counter::UploadInPlaceGroups), n(Counter::UploadHeadSubmits),
	            n(Counter::UploadHeadMoved), n(Counter::UploadHeadCopies),
	            static_cast<double>(n(Counter::UploadHeadBytes)) / 1048576.0, n(Counter::UploadHeadTouched),
	            n(Counter::UploadHeadUnknown), ms(Counter::UploadHeadNs), n(Counter::UploadHeadNotes),
	            n(Counter::UploadHeadSeen), n(Counter::UploadHeadMissed));
	if (n(Counter::PatchDraws) + n(Counter::TessPipelines) != 0) {
		std::printf("PERF tess %.1fs: patch_draws=%" PRIu64 " per_frame=%.1f %s pipelines=%" PRIu64
		            " miss=%" PRIu64 "/%.0fms\n",
		            seconds, n(Counter::PatchDraws),
		            static_cast<double>(n(Counter::PatchDraws)) /
		                static_cast<double>(std::max<uint64_t>(n(Counter::Frames), 1)),
		            Config::TessellationEnabled() ? "drawn" : "skipped", n(Counter::TessPipelines),
		            n(Counter::TessPipelineMisses), ms(Counter::TessPipelineMissNs));
	}
	std::printf("PERF frames %.1fs: f33=%" PRIu64 " f50=%" PRIu64 " f67=%" PRIu64 " flong=%" PRIu64 "\n",
	            seconds, n(Counter::Frames33), n(Counter::Frames50), n(Counter::Frames67),
	            n(Counter::FramesLong));
	if (n(Counter::RiKept) + n(Counter::RiChecked) != 0) {
		std::printf("PERF resolveinplace %.1fs: frames=%" PRIu64 " kept=%" PRIu64 " checked=%" PRIu64 " diffs=%" PRIu64
		            " resource_diffs=%" PRIu64 " raced=%" PRIu64 " slots=%" PRIu64 " batched=%" PRIu64 "\n",
		            seconds, n(Counter::Frames), n(Counter::RiKept), n(Counter::RiChecked), n(Counter::RiDiffs),
		            n(Counter::RiResourceDiffs), n(Counter::RiRaced), n(Counter::RiSlots), n(Counter::RiBatched));
	}
	if (n(Counter::DlShaderMisses) + n(Counter::DlTargetMisses) + n(Counter::DlFormatMisses) + n(Counter::DlDiffs) != 0) {
		// programs: shader stages looked up, about one shader lookup each.
		std::printf("PERF drawlookup %.1fs: frames=%" PRIu64 " programs=%" PRIu64 " shader_miss=%" PRIu64
		            " target_miss=%" PRIu64 " format_miss=%" PRIu64 " diffs=%" PRIu64 "\n",
		            seconds, n(Counter::Frames), n(Counter::ProgramCount), n(Counter::DlShaderMisses),
		            n(Counter::DlTargetMisses), n(Counter::DlFormatMisses), n(Counter::DlDiffs));
	}
	if (n(Counter::TiFind) + n(Counter::TiChecked) != 0) {
		std::printf("PERF texindex %.1fs: frames=%" PRIu64 " checked=%" PRIu64 " diffs=%" PRIu64 " find=%" PRIu64
		            "(%.2fms,clock=%.2fms) full=%" PRIu64 "(%.2fms) answered=%" PRIu64 " no_memo=%" PRIu64
		            " keepable=%" PRIu64 " proof=%" PRIu64 " removable=%" PRIu64 "(%.2fms) alias=%" PRIu64
		            " cand=%" PRIu64 " cand_same=%" PRIu64 " bucket=%" PRIu64 " rebuilt=%" PRIu64 "\n",
		            seconds, n(Counter::Frames), n(Counter::TiChecked), n(Counter::TiDiffs), n(Counter::TiFind),
		            ms(Counter::TiFindNs), ms(Counter::TiClockNs), n(Counter::TiFull), ms(Counter::TiFullNs),
		            n(Counter::TiAnswered), n(Counter::TiNoMemo), n(Counter::TiKeepable), n(Counter::TiProof),
		            n(Counter::TiRemovable), ms(Counter::TiRemovableNs), n(Counter::TiAlias), n(Counter::TiCand),
		            n(Counter::TiCandSame), n(Counter::TiBucket), n(Counter::TiCandRebuilt));
	}
	if (n(Counter::TessMissLs) + n(Counter::TessMissHs) + n(Counter::TessMissDs) +
	        n(Counter::TessDeferredDraws) !=
	    0) {
		// miss/inline: draw-thread misses / of which translated there.
		std::printf("PERF tessmiss %.1fs: ls=%" PRIu64 "/%" PRIu64 " hs=%" PRIu64 "/%" PRIu64 " ds=%" PRIu64
		            "/%" PRIu64 " inline=%.0fms miss=%.0fms deferred_draws=%" PRIu64 "\n",
		            seconds, n(Counter::TessMissLs), n(Counter::TessInlineLs), n(Counter::TessMissHs),
		            n(Counter::TessInlineHs), n(Counter::TessMissDs), n(Counter::TessInlineDs),
		            ms(Counter::TessInlineNs), ms(Counter::TessMissNs), n(Counter::TessDeferredDraws));
	}
	if (n(Counter::PsEmitQueued) + n(Counter::PsEmitDeferredDraws) != 0) {
		std::printf("PERF psemit %.1fs: queued=%" PRIu64 " deferred_draws=%" PRIu64 " waited=%" PRIu64
		            " wait=%.0fms writes=%" PRIu64 "\n",
		            seconds, n(Counter::PsEmitQueued), n(Counter::PsEmitDeferredDraws), n(Counter::PsEmitWaited),
		            ms(Counter::PsEmitWaitNs), n(Counter::PsEmitWrites));
	}
	if (BindProfMode() != 0) {
		std::printf("PERF bindback %.1fs: resolve=%.0fms targets=%.0fms pipeline=%.0fms vertex=%.0fms"
		            " dynamic=%.0fms record=%.0fms flush=%.0fms(%" PRIu64 ")\n",
		            seconds, ms(Counter::BackResolveNs), ms(Counter::BackTargetsNs), ms(Counter::BackPipelineNs),
		            ms(Counter::BackVertexNs), ms(Counter::BackDynamicNs), ms(Counter::BackRecordNs),
		            ms(Counter::BackFlushNs), n(Counter::BackFlushCount));
		std::printf("PERF tgtback %.1fs: records=%" PRIu64 " find=%.0fms(%" PRIu64 ",kept=%" PRIu64
		            ") remember=%.0fms merge=%.0fms key=%.0fms hash=%.0fms same_hash=%" PRIu64
		            "(%.0fms) same=%" PRIu64 "(%.0fms) reusable=%" PRIu64 "(%.0fms,meta=%" PRIu64 ") unkept=%" PRIu64
		            " epoch_moved=%" PRIu64 " reused=%" PRIu64 " refused=%" PRIu64 " verified=%" PRIu64
		            " mismatch=%" PRIu64 "\n",
		            seconds, n(Counter::TgtRecords), ms(Counter::TgtFindNs), n(Counter::TgtFindCount),
		            n(Counter::TgtFindKept),
		            ms(Counter::TgtRememberNs), ms(Counter::TgtMergeNs), ms(Counter::TgtKeyNs), ms(Counter::TgtHashNs),
		            n(Counter::TgtSameHash), ms(Counter::TgtSameHashNs), n(Counter::TgtSameExact),
		            ms(Counter::TgtSameExactNs), n(Counter::TgtReusable), ms(Counter::TgtReusableNs),
		            n(Counter::TgtReusableMeta), n(Counter::TgtUnkept), n(Counter::TgtEpochMoved),
		            n(Counter::TgtReused), n(Counter::TgtReplayRefused), n(Counter::TgtVerified),
		            n(Counter::TgtMismatch));
		std::printf("PERF tgtreuse %.1fs: reused=%" PRIu64 " targets=%" PRIu64 " cmp=%.1fms epoch=%.1fms lock=%.1fms"
		            " clear=%.1fms bind=%.1fms copy=%.1fms empty=%.1fms merge=%.1fms paths=%" PRIu64 "/%" PRIu64
		            "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 " meta_changed=%" PRIu64
		            " erased=%" PRIu64 " cleared=%" PRIu64 " acted=%" PRIu64 " kept=%" PRIu64
		            " verified_keeps=%" PRIu64 "\n",
		            seconds, n(Counter::TgtReused), n(Counter::TgtReuseTargets), ms(Counter::TgtReuseCmpNs),
		            ms(Counter::TgtReuseEpochNs), ms(Counter::TgtReuseLockNs), ms(Counter::TgtReuseClearNs),
		            ms(Counter::TgtReuseBindNs), ms(Counter::TgtReuseCopyNs), ms(Counter::TgtReuseEmptyNs),
		            ms(Counter::TgtReuseMergeNs), n(Counter::TgtClearNoMeta), n(Counter::TgtClearNoRange),
		            n(Counter::TgtClearNoMip), n(Counter::TgtClearSameCheck), n(Counter::TgtClearChecked),
		            n(Counter::TgtClearGpu), n(Counter::TgtClearReadMemory), n(Counter::TgtClearPlain),
		            n(Counter::TgtClearMetaChanged), n(Counter::TgtClearErased), n(Counter::TgtClearCleared),
		            n(Counter::TgtClearActed), n(Counter::TgtClearKept), n(Counter::TgtVerifiedKeeps));
		std::printf("PERF bind %.1fs: prepare=%.0fms find_buffers=%.0fms heap=%.0fms images=%.0fms buffers=%.0fms"
		            " commit=%.0fms(%" PRIu64 ") check=%.0fms transit=%.0fms push=%.0fms writes=%" PRIu64
		            " descriptors=%" PRIu64 "\n",
		            seconds, ms(Counter::BindPrepareNs), ms(Counter::BindFindBuffersNs), ms(Counter::BindHeapNs),
		            ms(Counter::BindImagesNs), ms(Counter::BindBuffersNs), ms(Counter::BindCommitNs),
		            n(Counter::BindCommitCount), ms(Counter::BindCheckNs), ms(Counter::BindTransitNs),
		            ms(Counter::BindPushNs), n(Counter::BindWriteCount), n(Counter::BindDescriptorCount));
		std::printf("PERF guest_dispatch_scope %.1fs: flush=%.0fms timeline=%.0fms fences=%.0fms priority=%.0fms invalidate=%.0fms protect=%.0fms\n",
		            seconds, ms(Counter::GuestScopeFlushNs), ms(Counter::GuestScopeTimelineNs), ms(Counter::GuestScopeFenceNs),
		            ms(Counter::GuestScopePriorityNs), ms(Counter::GuestScopeInvalidateNs), ms(Counter::GuestScopeProtectNs));
		std::printf("PERF guest_dispatch_phases %.1fs: prepare_elapsed=%.0fms batch=%.0fms preflight=%.0fms drain=%.0fms"
		            " anchors=%.0fms publish=%.0fms publish_initial_retire=%.0fms fill=%.0fms dma=%.0fms cleanup=%.0fms\n",
		            seconds, ms(Counter::GuestDispatchCpuPrepareNs), ms(Counter::GuestDispatchBatchNs),
		            ms(Counter::GuestScopePreflightNs), ms(Counter::GuestScopeDrainNs), ms(Counter::GuestDispatchAnchorsNs),
		            ms(Counter::GuestDispatchPublishNs), ms(Counter::GuestDispatchPublishInitialRetireNs), ms(Counter::GuestDispatchFillNs), ms(Counter::GuestDispatchDmaNs),
		            ms(Counter::GuestDispatchCleanupNs));
		std::printf("PERF guest_compute_plans %.1fs: hits=%" PRIu64 " translations=%" PRIu64 "\n",
		            seconds, n(Counter::GuestComputePlanHits), n(Counter::GuestComputePlanTranslations));
		std::printf("PERF guest_sampled_image_cache %.1fs: snapshotted_bytes=%" PRIu64 " reused_bytes=%" PRIu64 "\n",
		            seconds,n(Counter::GuestSampledSnapshotBytes),n(Counter::GuestSampledSnapshotReuseBytes));
		std::printf("PERF guest_direct_release %.1fs: clock_retire=%.1fms label_retire=%.1fms\n",
		            seconds, ms(Counter::GuestReleaseDirectClockRetireNs), ms(Counter::GuestReleaseDirectLabelRetireNs));
		std::printf("PERF retired_boundaries %.1fs: idle=%" PRIu64 " flip_effect=%" PRIu64 " flip_prepare=%" PRIu64 "\n",
		            seconds,n(Counter::IdleRetirementReuses),n(Counter::GuestFlipEffectRetirementReuses),n(Counter::GuestFlipPrepareRetirementReuses));
		std::printf("PERF submit_causes %.1fs: total=%" PRIu64 " dispatch_scope=%" PRIu64 " draw_scope=%" PRIu64
		            " other_scope=%" PRIu64 " code_capture=%" PRIu64 " dma_probe=%" PRIu64
		            " pm4_flush=%" PRIu64 " scheduler_wait=%" PRIu64
		            " buffer_only_dispatches=%" PRIu64 " buffer_only_copies=%" PRIu64 " batched_readback_copies=%" PRIu64
		            " batched_dcc_checks=%" PRIu64 " batched_dcc_updates=%" PRIu64
		            " reused_image_bytes=%" PRIu64 " image_reuse_compare_refused=%" PRIu64 " cleanup_retire_skips=%" PRIu64 " code_retire_reuses=%" PRIu64
		            " acquire_retire_reuses=%" PRIu64 " release_retire_reuses=%" PRIu64
		            " release_irq_retire_reuses=%" PRIu64 " release_reused_irq_callbacks=%" PRIu64
		            " scope_entry_retire_reuses=%" PRIu64 " reused_readback_buffers=%" PRIu64 " scalar_retire_reuses=%" PRIu64
		            " scope_exit_retire_reuses=%" PRIu64 " cp_slice_retire_reuses=%" PRIu64 " clock_irq_retired=%" PRIu64 " clock_irq_drained=%" PRIu64 " draw_scope_retire_reuses=%" PRIu64 " draw_readback_in_scope=%" PRIu64
		            " draw_finish_retire_reuses=%" PRIu64 " readback_seed_avoided_bytes=%" PRIu64 " readback_single_mip=%" PRIu64 " code_retire_skips=%" PRIu64 " code_retire_skip_fallbacks=%" PRIu64 "\n",
		            seconds, n(Counter::Submits), n(Counter::GuestDispatchScopeSubmits), n(Counter::GuestDrawScopeSubmits),
		            n(Counter::GuestOtherScopeSubmits), n(Counter::GuestCodeCaptureSubmits), n(Counter::GuestDmaProbeSubmits),
		            n(Counter::CpBufferFlushSubmits), n(Counter::SchedulerWaitSubmits),
		            n(Counter::GuestDispatchBufferOnlyGroups), n(Counter::GuestDispatchBufferOnlyCopies),
		            n(Counter::GuestDispatchBatchedReadbackCopies), n(Counter::GuestDispatchBatchedDccChecks), n(Counter::GuestDispatchBatchedDccUpdates),
		            n(Counter::GuestImageMirrorReuseBytes), n(Counter::GuestImageMirrorCompareRefused), n(Counter::GuestScopeCleanupRetirementSkips),
		            n(Counter::GuestCodeCaptureRetirementReuses), n(Counter::GuestAcquireRetirementReuses),
		            n(Counter::GuestReleaseRetirementReuses), n(Counter::GuestReleaseIrqRetirementReuses),
		            n(Counter::GuestReleaseReusedIrqCallbacks), n(Counter::GuestScopeEntryRetirementReuses), n(Counter::GuestDispatchReusedReadbackBuffers),
		            n(Counter::GuestScalarRetirementReuses), n(Counter::GuestScopeExitRetirementReuses), n(Counter::CpSliceRetirementReuses), n(Counter::GuestReleaseClockIrqRetired), n(Counter::GuestReleaseClockIrqDrained), n(Counter::GuestDrawScopeRetirementReuses), n(Counter::GuestDrawReadbackInScope),
		            n(Counter::GuestDrawFinishRetirementReuses), n(Counter::GuestImageReadbackSeedAvoidedBytes),
		            n(Counter::GuestImageSingleMipReadbacks), n(Counter::GuestCodeCaptureRetireSkips), n(Counter::GuestCodeCaptureRetireSkipFallbacks));
	}
	if (BindProfEnabled()) {
		decltype(g_submit_sites) sites;
		uint64_t overflow;
		{
			std::lock_guard lock(g_submit_sites_mutex);
			sites = g_submit_sites;
			for (auto& site: g_submit_sites) {
				site.count = 0;
				site.locally_retired_empty = 0;
			}
			overflow = std::exchange(g_submit_sites_overflow, 0);
		}
		std::printf("PERF submit_sites %.1fs: overflow=%" PRIu64, seconds, overflow);
		for (const auto& site: sites) {
			if (!site.count) continue;
			const std::string_view path = site.origin.file_name();
			const auto file = path.substr(path.find_last_of("/\\") + 1);
			std::printf(" %.*s:%u=%" PRIu64 "/%" PRIu64, static_cast<int>(file.size()), file.data(), site.origin.line(),
			            site.count, site.locally_retired_empty);
		}
		std::putchar('\n');
	}
	if (SrtProfEnabled()) {
		std::printf("PERF srtsplit %.1fs: lookups=%" PRIu64 " refresh=%.0fms walk=%.0fms eval=%.0fms spec=%.0fms match=%.0fms"
		            " same_perm=%" PRIu64 " multi_perm=%" PRIu64 " miss=%" PRIu64 " user_same=%" PRIu64
		            " desc_same=%" PRIu64 " flat_same=%" PRIu64 " no_load=%" PRIu64 " loads=%" PRIu64
		            " flat_words=%" PRIu64 " flat_needed=%" PRIu64 "/%" PRIu64 " buffers=%" PRIu64 " images=%" PRIu64 " heap_images=%" PRIu64
		            " conv_images=%" PRIu64 " samplers=%" PRIu64 " no_res=%" PRIu64 " heap_only=%" PRIu64
		            " with_buf=%" PRIu64 " with_img=%" PRIu64 " with_samp=%" PRIu64 " format_spec=%" PRIu64
		            " find_image=%.0fms sampler=%.0fms obtain=%.0fms upload=%.0fms view=%.0fms\n",
		            seconds, n(Counter::SrtLookups), ms(Counter::SrtRefreshNs), ms(Counter::SrtWalkNs),
		            ms(Counter::SrtEvalNs), ms(Counter::SrtSpecNs), ms(Counter::SrtMatchNs), n(Counter::SrtSamePerm),
		            n(Counter::SrtMultiPerm), n(Counter::SrtMiss), n(Counter::SrtUserSame), n(Counter::SrtDescSame),
		            n(Counter::SrtFlatSame), n(Counter::SrtNoLoad), n(Counter::SrtLoads), n(Counter::SrtFlatWords), n(Counter::SrtFlatNeeded), n(Counter::SrtFlatPlan),
		            n(Counter::SrtBuffers), n(Counter::SrtImages), n(Counter::SrtHeapImages), n(Counter::SrtConvImages),
		            n(Counter::SrtSamplers), n(Counter::SrtNoResources), n(Counter::SrtHeapOnly),
		            n(Counter::SrtWithBuffers), n(Counter::SrtWithImages), n(Counter::SrtWithSamplers),
		            n(Counter::SrtFormatSpec), ms(Counter::BindFindImageNs), ms(Counter::BindSamplerNs),
		            ms(Counter::BindObtainNs), ms(Counter::BindUploadNs), ms(Counter::BindViewNs));
	}
	if (n(Counter::BmCalls) + n(Counter::FbSlots) != 0) {
		std::printf("PERF bindmemo %.1fs: frames=%" PRIu64 " calls=%" PRIu64 "(%.2fms,clock=%.2fms) null=%" PRIu64
		            "(%.2fms) written=%" PRIu64 "(%.2fms) stream=%" PRIu64 "(%.2fms) work=%" PRIu64 "(%.2fms) clean=%" PRIu64
		            "(%.2fms) texel=%" PRIu64 "(%.2fms) slot_hit=%" PRIu64 "(%.2fms) slot_texel=%" PRIu64 "(%.2fms) slot_diff=%" PRIu64
		            " range_hit=%" PRIu64 "(%.2fms) find=%" PRIu64 "(%.2fms,clock=%.2fms) find_hit=%" PRIu64 "(%.2fms)\n",
		            seconds, n(Counter::Frames), n(Counter::BmCalls), ms(Counter::BmNs), ms(Counter::BmClockNs),
		            n(Counter::BmNull), ms(Counter::BmNullNs), n(Counter::BmWritten), ms(Counter::BmWrittenNs),
		            n(Counter::BmStream), ms(Counter::BmStreamNs), n(Counter::BmWork), ms(Counter::BmWorkNs),
		            n(Counter::BmClean), ms(Counter::BmCleanNs), n(Counter::BmTexel), ms(Counter::BmTexelNs),
		            n(Counter::BmSlotHit), ms(Counter::BmSlotHitNs), n(Counter::BmSlotTexel), ms(Counter::BmSlotTexelNs),
		            n(Counter::BmSlotDiff), n(Counter::BmRangeHit), ms(Counter::BmRangeHitNs), n(Counter::FbSlots),
		            ms(Counter::FbNs), ms(Counter::FbClockNs), n(Counter::FbHit), ms(Counter::FbHitNs));
	}
	if (n(Counter::BvFindChecked) + n(Counter::BvBindChecked) + n(Counter::BvBindMisses) != 0) {
		std::printf("PERF bindverify %.1fs: find_checked=%" PRIu64 " find_diffs=%" PRIu64 " bind_checked=%" PRIu64
		            " bind_diffs=%" PRIu64 " bind_raced=%" PRIu64 " bind_misses=%" PRIu64 "\n",
		            seconds, n(Counter::BvFindChecked), n(Counter::BvFindDiffs), n(Counter::BvBindChecked),
		            n(Counter::BvBindDiffs), n(Counter::BvBindRaced), n(Counter::BvBindMisses));
	}
	if (n(Counter::SpecShapeOff) + n(Counter::SpecShapeSame) + n(Counter::SpecShapeOther) != 0) {
		const auto mean_us = [&](Counter count, Counter time) {
			return n(count) != 0 ? static_cast<double>(n(time)) / 1e3 / static_cast<double>(n(count)) : 0.0;
		};
		std::printf("PERF specshape %.1fs: frames=%" PRIu64 " off=%" PRIu64 "(%.2fus) same=%" PRIu64
		            "(%.2fus) other=%" PRIu64 "(%.2fus) tables=%" PRIu64 " diffs=%" PRIu64 "\n",
		            seconds, n(Counter::Frames), n(Counter::SpecShapeOff),
		            mean_us(Counter::SpecShapeOff, Counter::SpecShapeOffNs), n(Counter::SpecShapeSame),
		            mean_us(Counter::SpecShapeSame, Counter::SpecShapeSameNs), n(Counter::SpecShapeOther),
		            mean_us(Counter::SpecShapeOther, Counter::SpecShapeOtherNs), n(Counter::SpecShapeTables),
		            n(Counter::SpecShapeDiffs));
	}
	const auto walk = ShaderRecompiler::IR::TakeWalkStats();
	if (walk.walks != 0 || walk.reuse_checks != 0) {
		std::printf("PERF srtwalk %.1fs: walk=%.0fms(%" PRIu64 ") backing_reads=%" PRIu64
		            " fault_reads=%" PRIu64 " protected_calls=%" PRIu64 "(%.0fms,synced=%" PRIu64 ") evictions=%" PRIu64
		            " reuse=%" PRIu64 "/%" PRIu64 "(%.0fms,diffs=%" PRIu64 ") inlined=%" PRIu64 "/%" PRIu64
		            " inline_checks=%" PRIu64 "(diffs=%" PRIu64 ")\n",
		            seconds, static_cast<double>(walk.ns) / 1e6, walk.walks, walk.backing_reads,
		            walk.fault_reads, walk.protected_calls, static_cast<double>(walk.protected_ns) / 1e6,
		            walk.protected_synced, walk.protected_evictions, walk.reuse_hits, walk.reuse_checks,
		            static_cast<double>(walk.reuse_ns) / 1e6, walk.reuse_diffs, walk.inlined, walk.thunks,
		            walk.inline_checks, walk.inline_diffs);
	}
	if (n(Counter::AsyncSkipped) + n(Counter::AsyncBlockWrites) + n(Counter::AsyncBlockDepthOnly) +
	        n(Counter::AsyncBlockQuery) + n(Counter::AsyncBlockPasses) + n(Counter::AsyncBlockCap) +
	            n(Counter::AsyncBlockNotRedrawn) + n(Counter::AsyncProbes) !=
	        0) {
		std::printf("PERF async %.1fs: skipped=%" PRIu64 " skip_frames=%" PRIu64 "/%" PRIu64
		            " blocked_writes=%" PRIu64 " blocked_depth_only=%" PRIu64 " blocked_query=%" PRIu64
		            " blocked_passes=%" PRIu64 " blocked_cap=%" PRIu64 " blocked_not_redrawn=%" PRIu64
		            " probes=%" PRIu64 "(hit=%" PRIu64 " %.1fms)\n",
		            seconds, n(Counter::AsyncSkipped), n(Counter::AsyncSkipFrames), n(Counter::Frames),
		            n(Counter::AsyncBlockWrites), n(Counter::AsyncBlockDepthOnly), n(Counter::AsyncBlockQuery),
		            n(Counter::AsyncBlockPasses), n(Counter::AsyncBlockCap), n(Counter::AsyncBlockNotRedrawn),
		            n(Counter::AsyncProbes), n(Counter::AsyncProbeHits), ms(Counter::AsyncProbeNs));
	}
	if (n(Counter::PrefetchScans) + n(Counter::GfxWaitBack) + n(Counter::GfxWaitFront) != 0) {
		std::printf("PERF prefetch %.1fs: scans=%" PRIu64 " records=%" PRIu64 " no_targets=%" PRIu64
		            " no_key=%" PRIu64 " known=%" PRIu64 " started=%" PRIu64 " wait_back=%" PRIu64
		            "(%.0fms) wait_front=%" PRIu64 "(%.0fms)\n",
		            seconds, n(Counter::PrefetchScans), n(Counter::PrefetchRecords), n(Counter::PrefetchNoTargets),
		            n(Counter::PrefetchNoKey), n(Counter::PrefetchKnown), n(Counter::PrefetchStarted),
		            n(Counter::GfxWaitBack), ms(Counter::GfxWaitBackNs), n(Counter::GfxWaitFront),
		            ms(Counter::GfxWaitFrontNs));
	}
	if (n(Counter::FlipsNoSuspend) != 0) {
		std::printf("PERF flipgc %.1fs: flips_without_suspend=%" PRIu64 " frames=%" PRIu64 "\n", seconds,
		            n(Counter::FlipsNoSuspend), n(Counter::Frames));
	}
	if (n(Counter::DescSetAllocs) + n(Counter::DescPoolCreates) != 0) {
		static uint64_t pools = 0; // pools are only destroyed with their heap: created = alive
		pools += n(Counter::DescPoolCreates);
		std::printf("PERF descheap %.1fs: sets=%" PRIu64 " pool_full=%" PRIu64 " resets=%" PRIu64
		            " created=%" PRIu64 " pools=%" PRIu64 "\n",
		            seconds, n(Counter::DescSetAllocs), n(Counter::DescPoolFull), n(Counter::DescPoolResets),
		            n(Counter::DescPoolCreates), pools);
	}
	if (const auto* bounds = g_bounds_counters.load(std::memory_order_relaxed); bounds != nullptr) {
		// Totals since launch; nonzero_loads must stay 0.
		std::printf("PERF bounds verify: oob_loads=%u nonzero_loads=%u oob_stores=%u tail_reads=%u\n",
		            bounds[0], bounds[1], bounds[2], bounds[3]);
	}
	CmdRecord::Report(seconds);
	EopAtGpu::Report(seconds);
	VramStats::Report(seconds);
	BufferCache::ReportImport(seconds);
	BufferCache::ReportStreamReuse(seconds, n(Counter::Frames));
	BufferCache::ReportWrittenDefer(seconds, n(Counter::Frames));
	ImageSkipVerify::Report(seconds, n(Counter::Frames));
	RenderContext::ReportUnmapWait(seconds, n(Counter::Frames));
	RecorderHostCopy::Report(seconds, n(Counter::Frames));
	CpSplitProf::Report(seconds);
	CpPipeline::Report(seconds);
	DispatchChain::Report(seconds, n(Counter::Frames));
	MemTrackProf::Report(seconds, n(Counter::Frames));
	LateRead::Report(seconds, n(Counter::Frames));
	EagerReadback::Report(seconds, n(Counter::Frames));
	LibKernel::Memory::ReportSparseCopyCache();
	LibKernel::Memory::ReportViewIndex();
	GuestStacks::Report();
	ShaderPretranslate::Report();
	LibKernel::IoStats::Report(seconds);
	std::fflush(stdout);
}

} // namespace Libs::Graphics::PerfStats
