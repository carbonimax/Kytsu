#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "common/emulatorConfig.h"
#include "common/onceValue.h"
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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <tuple>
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
thread_local bool                               g_gpu_thread = false;
const auto                                      g_epoch      = std::chrono::steady_clock::now();
std::atomic<int64_t>                            g_last_flip_arg {0};
std::atomic<uint64_t>                           g_recent_frame_us {0};
std::atomic<uint64_t>                           g_last_present_us {0};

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

bool Enabled() noexcept {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_PERF_STATS");
		return value != nullptr && std::atoi(value) != 0;
	}));
	return enabled;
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

bool AbOff(const char* flag) noexcept {
	static const char* driven = std::getenv("KYTY_AB_FLAG");
	return g_ab_period != 0 && g_ab_arm.load(std::memory_order_relaxed) == 0 && driven != nullptr &&
	       std::strcmp(driven, flag) == 0;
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
	struct Recorder {
		std::FILE*                                                file = nullptr;
		std::vector<std::tuple<uint64_t, int64_t, uint32_t>> pending;
	};
	static Recorder* recorder = [] {
		auto*       r    = new Recorder;
		const char* path = std::getenv("KYTY_FRAME_TIMES");
		if (path != nullptr && path[0] != '\0') {
			r->file = std::fopen(path, "w");
		}
		if (r->file != nullptr) {
			const auto local = LocalNow();
			std::fprintf(r->file, "# start %02d:%02d:%02d steady_us=%" PRIu64 "\n", local.tm_hour,
			             local.tm_min, local.tm_sec, NowUs());
			std::fflush(r->file);
		}
		return r;
	}();
	if (recorder->file == nullptr) {
		return;
	}
	// Presentation runs on one thread.
	recorder->pending.emplace_back(NowUs(), g_last_flip_arg.load(std::memory_order_relaxed), arm);
	if (recorder->pending.size() >= 32) {
		for (const auto& [us, arg, frame_arm]: recorder->pending) {
			if (g_ab_period != 0) {
				std::fprintf(recorder->file, "%" PRIu64 " %" PRId64 " %u\n", us, arg, frame_arm);
			} else {
				std::fprintf(recorder->file, "%" PRIu64 " %" PRId64 "\n", us, arg);
			}
		}
		std::fflush(recorder->file);
		recorder->pending.clear();
	}
}

namespace {
std::atomic<const volatile uint32_t*> g_bounds_counters {nullptr};
} // namespace

void SetStorageBoundsCounters(const volatile uint32_t* counters) noexcept {
	g_bounds_counters.store(counters, std::memory_order_relaxed);
}

void MaybeReport() noexcept {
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
	std::array<uint64_t, CounterCount> v {};
	for (size_t i = 0; i < CounterCount; i++) {
		v[i] = g_counters[i].exchange(0, std::memory_order_relaxed);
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
	std::printf("PERF staging %.1fs: write=%.1fms bytes=%.1fMB copies=%" PRIu64 "\n", seconds,
	            ms(Counter::StagingWriteNs), static_cast<double>(n(Counter::StagingWriteBytes)) / 1048576.0,
	            n(Counter::StagingWriteCount));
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
		            " resource_diffs=%" PRIu64 " raced=%" PRIu64 "\n",
		            seconds, n(Counter::Frames), n(Counter::RiKept), n(Counter::RiChecked), n(Counter::RiDiffs),
		            n(Counter::RiResourceDiffs), n(Counter::RiRaced));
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
	if (const auto walk = ShaderRecompiler::IR::TakeWalkStats(); walk.walks != 0 || walk.reuse_checks != 0) {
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
	GuestStacks::Report();
	ShaderPretranslate::Report();
	LibKernel::IoStats::Report(seconds);
	std::fflush(stdout);
}

} // namespace Libs::Graphics::PerfStats
