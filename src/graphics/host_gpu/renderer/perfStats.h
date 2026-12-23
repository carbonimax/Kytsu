#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PERFSTATS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PERFSTATS_H_

#include <atomic>
#include <chrono>
#include <cstdint>

// Measurement counters of the command processor (GPU thread), shader translation, pipeline creation
// and host timeline waits, reported as one "PERF stats" console line every 5 seconds.
//
// KYTY_PERF_STATS=1 enables the report (default 0: counters are not even timed).
// KYTY_FRAME_TIMES=<file> writes one line per presented frame (independent of KYTY_PERF_STATS).
//
// Portable (std::chrono and relaxed atomics only); safe on any host thread.
namespace Libs::Graphics::PerfStats {

enum class Counter : uint32_t {
	Frames,            // guest frames (suspend points) processed by the GPU thread
	GpuBusyNs,         // GPU thread processing guest submissions and commands
	DrawNs,            // draw packets (preparation + recording)
	DrawCount,
	DispatchNs,        // dispatch packets (preparation + recording)
	DispatchCount,
	ProgramNs,         // program lookup per stage (resource materialization + permutation search)
	ProgramCount,
	SrtNs,             // resource materialization alone (SRT walks)
	RecompileNs,       // guest shader translation + SPIR-V emission (permutation miss)
	RecompileCount,
	GfxPipelineNs,     // vkCreateGraphicsPipelines
	GfxPipelineCount,
	GfxPipelineHits,   // driver pipeline-cache hits (pipeline creation feedback)
	GfxPipelineHitNs,
	GfxPipelineMisses,
	GfxPipelineMissNs,
	CsPipelineNs,      // vkCreateComputePipelines
	CsPipelineCount,
	WaitGpuThreadNs,   // GPU thread blocked on the host GPU timeline
	WaitGpuThreadCount,
	WaitOtherNs,       // other threads blocked on the host GPU timeline
	WaitOtherCount,
	Submits,           // vkQueueSubmit calls
	IdleSubmits,       // of which KYTY_IDLE_SUBMIT submissions
	SideReadNs,        // KYTY_SYNC_SIDE_READS: GPU thread waiting for readback-queue copies
	SideReadCount,
	FlipSlotWaits,     // GPU thread waits for a flip queue slot
	FlipSlotCommands,  // of which ran queued commands instead of sleeping
	// KYTY_BIND_PROF=1 (with KYTY_PERF_STATS=1): resource binding of draws and dispatches.
	BindPrepareNs,     // PrepareBindings: texture resolution, samplers, shader data
	BindFindBuffersNs, // FindBuffers: buffer cache lookups
	BindHeapNs,        // ImageHeap::Rebind
	BindImagesNs,      // RebindImages: image views
	BindBuffersNs,     // RebindBuffers: storage buffer views, uploads
	BindCommitNs,      // CommitBindings, whole
	BindCheckNs,       // of which stage checks + image heap commit
	BindTransitNs,     // of which image layout transitions
	BindPushNs,        // of which push descriptors / set update + bind (record hook or driver)
	BindCommitCount,   // CommitBindings calls
	BindWriteCount,    // vk::WriteDescriptorSet entries
	BindDescriptorCount, // descriptors in those writes
	// KYTY_SRT_PROF=1 (with KYTY_PERF_STATS=1): program lookups that found a cached source (GPU thread).
	SrtLookups,        // lookups timed
	SrtRefreshNs,      // call-source refresh (GPU-selected call targets)
	SrtWalkNs,         // WalkSrt: x86 walker or walk reuse
	SrtEvalNs,         // descriptor evaluation, indirect tables, sampler checks
	SrtSpecNs,         // BuildResourceSpecialization
	SrtMatchNs,        // permutation search and the rest of the lookup
	SrtSamePerm,       // chose the entry's previous permutation
	SrtMultiPerm,      // entry has more than one permutation
	SrtMiss,           // no permutation matched (translation follows)
	SrtUserSame,       // user data equal to the entry's previous lookup
	SrtDescSame,       // buffer/image/sampler descriptors equal to the previous lookup
	SrtFlatSame,       // flattened SRT equal to the previous lookup
	SrtNoLoad,         // walk loaded no guest memory (descriptors from user data only)
	SrtLoads,          // guest loads of the walks (memo count)
	SrtFlatWords,      // flattened SRT dwords (scalar values the shader reads)
	SrtFlatNeeded,     // of the plan's flattened SRT reads, those descriptors/selectors/conditions depend on
	SrtFlatPlan,       // the plan's flattened SRT reads
	SrtBuffers,        // buffer resources
	SrtImages,         // image resources, of which
	SrtHeapImages,     //   resident image heap roots/kinds
	SrtConvImages,     //   images needing a format conversion in the shader
	SrtSamplers,       // sampler resources
	SrtNoResources,    // lookups without buffers, images or samplers
	SrtHeapOnly,       // lookups whose resources are all heap images
	SrtWithBuffers,    // lookups with at least one buffer
	SrtWithImages,     // lookups with at least one non-heap image
	SrtWithSamplers,   // lookups with at least one sampler
	SrtFormatSpec,     // lookups whose specialization depends on a descriptor format/stride/type field
	BindFindImageNs,   // of prepare/images: TextureCache::FindImage (resolution + tracking)
	BindSamplerNs,     // of prepare: sampler cache
	BindObtainNs,      // of buffers: NativeStorageBuffer (buffer cache, uploads)
	BindUploadNs,      // of buffers: flattened SRT + shader data stream uploads
	BindViewNs,        // of images: TextureCache::FindTexture (views)
	// KYTY_BIND_PROF (1 or 2): CP back thread only (records of KYTY_CP_PIPELINE), "PERF bindback" line.
	BackResolveNs,     // PrepareDrawRenderState after the lookup: color/depth target resolution
	BackTargetsNs,     // AcquireRenderTargets
	BackPipelineNs,    // FindGraphicsPipeline / GetGraphicsPipeline (key + lookup)
	BackVertexNs,      // vertex/index/indirect-args buffers (AcquireVertexBuffers, PrepareIndexBuffer)
	BackDynamicNs,     // dynamic state update + commit
	BackRecordNs,      // the per-pass recording loop, whole (commit, dynamic state, barriers, emission)
	BackFlushNs,       // CommandScheduler::Flush: submission + next command buffer
	BackFlushCount,
	// KYTY_BIND_PROF (1 or 2), CP back thread: target resolution split and repeats ("PERF tgtback" line).
	TgtRecords,        // records that resolved their targets on the back
	TgtFindNs,         // TextureCache::FindImage of the targets (search + access tick + metadata clear)
	TgtFindCount,
	TgtFindKept,       // searches FindImageMemo may keep (same result while the image epoch holds)
	TgtRememberNs,     // RememberTarget (KYTY_PIPELINE_PARALLEL prediction): key hash + map write
	TgtMergeNs,        // MergeAliasedColorTargets + per-target pass slots
	TgtKeyNs,          // exact target inputs: compare with the previous record + capture
	TgtHashNs,         // the prediction keys (ColorTargetKey/DepthTargetKey) of every record (profiling only)
	TgtSameHash,       // records with mrt_mask and prediction keys equal to the previous record's
	TgtSameHashNs,     // their resolution time (whole block)
	TgtSameExact,      // records with exact target inputs equal to the previous record's
	TgtSameExactNs,
	TgtReusable,       // of exact: previous searches kept and the image epoch unchanged
	TgtReusableNs,
	TgtReusableMeta,   // targets of reusable records with DCC/CMASK metadata (clear replay needed)
	TgtUnkept,         // of exact: a previous search not keepable (insert, alias, heap wait)
	TgtEpochMoved,     // of exact: kept, but an image was (un)registered since
	TgtReused,         // KYTY_TARGET_REUSE=1: records that took the previous resolution
	TgtReplayRefused,  // =1: reusable, but the replay found the epoch moved or an image gone
	TgtVerified,       // KYTY_TARGET_REUSE=2: reusable records resolved anyway and compared
	TgtMismatch,       // =2: of verified, resolution differs from the previous record's
	// KYTY_BIND_PROF + KYTY_TARGET_REUSE=1, reused records ("PERF tgtreuse"): chained timestamps; the
	// last bucket is empty (the clock's own cost, to subtract once per bucket when reading them).
	TgtReuseCmpNs,     // SameTargetInputs
	TgtReuseEpochNs,   // the image epoch read before the replay (m_lock)
	TgtReuseLockNs,    // the kept finds + ReplayKeptFinds (one locked section)
	TgtReuseClearNs,   // color metadata clear replay (MaterializeColorClear per target)
	TgtReuseBindNs,    // BindRenderTarget per target
	TgtReuseCopyNs,    // infos into the draw state
	TgtReuseEmptyNs,   // nothing: the clock
	TgtReuseMergeNs,   // MergeAliasedColorTargets + pass slots
	TgtReuseTargets,   // replayed targets
	// Replayed MaterializeColorClear: return taken (TextureCache::ColorClearResult::Path order), effects.
	TgtClearNoMeta,
	TgtClearNoRange,
	TgtClearNoMip,
	TgtClearSameCheck,
	TgtClearChecked,
	TgtClearGpu,
	TgtClearReadMemory,
	TgtClearPlain,
	TgtClearMetaChanged, // image.info.metadata differed from the description's
	TgtClearErased,      // a surface metadata entry was removed
	TgtClearCleared,     // a slice cleared from CPU-read metadata
	TgtClearActed,       // any effect (the above, a check stored, a GPU clear)
	TgtClearKept,        // not run again: it would do nothing (KYTY_TARGET_REUSE=1)
	TgtVerifiedKeeps,    // =2: kept clears checked against the resolution
	// KYTY_ASYNC_PIPELINE (default on): draws skipped while their pipeline is created, guest frames
	// with a skipped draw, and the misses that waited, by why the draw could not be skipped.
	AsyncSkipped,
	AsyncSkipFrames,
	AsyncBlockWrites,    // writes buffers, images or memory by address
	AsyncBlockDepthOnly, // no color attachment (depth-only: later passes test or sample it)
	AsyncBlockQuery,     // an occlusion query counts its samples
	AsyncBlockPasses,    // aliased-target passes
	AsyncBlockCap,       // skipped for ASYNC_PIPELINE_SKIP_FRAMES guest frames, still queued
	AsyncProbes,         // missing pipelines asked to the driver cache by a probe thread (KYTY_PIPELINE_PROBE_THREADS)
	AsyncProbeHits,
	AsyncProbeNs,
	AsyncBlockNotRedrawn, // a target with no real draw in an earlier, recent guest frame (new, or drawn once then sampled)
	// Pipeline prefetch of queued draws ("PERF prefetch"): hook calls, records looked at, records whose
	// targets or key could not be predicted, keys already known, keys handed to workers; graphics
	// pipelines the draw thread waited for, on the back thread and on the GPU thread.
	PrefetchScans,
	PrefetchRecords,
	PrefetchNoTargets,
	PrefetchNoKey,
	PrefetchKnown,
	PrefetchStarted,
	GfxWaitBack,
	GfxWaitBackNs,
	GfxWaitFront,
	GfxWaitFrontNs,
	FlipsNoSuspend,      // flips with no suspend point since the previous flip (FlipGcPolicy)
	StagingWriteNs,      // guest bytes written into the upload staging ring (any thread)
	StagingWriteBytes,
	StagingWriteCount,
	// Descriptor heaps ("PERF descheap" line): sets allocated, pools recycled once the GPU is done
	// with them, allocations that found the current pool full, and new pools.
	DescSetAllocs,
	DescPoolResets,
	DescPoolFull,
	DescPoolCreates,
	PatchDraws,          // tessellation patch draws, drawn or skipped (--no-tessellation)
	TessPipelines,       // tessellation pipelines created, of which
	TessPipelineMisses,  //   missed the pipeline cache
	TessPipelineMissNs,
	// LS, HS and DS program misses on the draw thread ("PERF tessmiss"), and those it translated
	// itself; the others (KYTY_TESS_PRETRANSLATE) were translated by a worker and only emitted there.
	TessMissLs,
	TessMissHs,
	TessMissDs,
	TessInlineLs,
	TessInlineHs,
	TessInlineDs,
	TessInlineNs,      // draw-thread preparation + translation of those
	TessMissNs,        // whole misses (translation, emission, module)
	TessDeferredDraws, // KYTY_TESS_PRETRANSLATE: draws skipped while a worker translates their stages
	// KYTY_PS_EMIT_ASYNC: pixel permutations handed to a worker, draws skipped meanwhile, draws that
	// waited for one (and their wait), emitted programs that write memory (must stay 0).
	PsEmitQueued,
	PsEmitDeferredDraws,
	PsEmitWaited,
	PsEmitWaitNs,
	PsEmitWrites,
	// Presented frames by interval, in 60 Hz vsync buckets: < 41.7 ms (33), < 58.3 ms (50),
	// < 75 ms (67), longer ("PERF frames").
	Frames33,
	Frames50,
	Frames67,
	FramesLong,
	// KYTY_RESOLVE_INPLACE (descriptors.cpp, "PERF resolveinplace"): textures bound in place, and with =2
	// those resolved again by the main path and compared.
	RiKept,
	RiChecked,
	RiDiffs,
	RiResourceDiffs, // the address said same resource, the full comparison did not
	RiRaced,         // only the image differed, and the texture cache epoch moved between the lookups
	// KYTY_TEXTURE_ADDR_INDEX (textureCache.cpp, "PERF texindex"), all threads. =2: searches the address
	// lookup answered, compared with the full search. KYTY_TEX_INDEX_STATS=1 (measurement): the rest.
	TiChecked,
	TiDiffs,
	TiFind,          // FindImage calls, of which
	TiFindNs,        //   their whole time (one clock pair each, see TiClockNs)
	TiClockNs,       //   one empty clock pair per timed call (to subtract)
	TiFull,          //   full searches (FindImageLocked), of which
	TiFullNs,
	TiAnswered,      //     answered by the address lookup (=1)
	TiNoMemo,        //     the caller passed no FindImageMemo
	TiKeepable,      //     main path ran and its result may be kept (no alias, insert, free or merge)
	TiProof,         //     no BcAlias possible (class counts)
	TiRemovable,     //     keepable and no BcAlias possible: what the address lookup can answer
	TiRemovableNs,
	TiAlias,         //     main path: a candidate BcAlias::Matches the description
	TiCand,          //     main path: candidates examined
	TiCandSame,      //     main path: of which at the description's address
	TiBucket,        //     entries of the description's first page
	TiCandRebuilt,   // FindImageCandidates lists rebuilt (FindImagesInRegion walks)
	// KYTY_BIND_MEMO_STATS=1 (measurement; needs KYTY_PERF_STATS=1), CP back thread only: buffer slot
	// lookups a memo could keep ("PERF bindmemo"). Each *Ns includes one clock read (BmClockNs per call).
	BmCalls,       // RebindBuffers: NativeStorageBuffer calls
	BmNs,
	BmClockNs,     // one empty clock pair per call (to subtract)
	BmNull,        // null range
	BmNullNs,
	BmWritten,     // written binding
	BmWrittenNs,
	BmStream,      // read copied into the stream buffer (CPU-dirty range)
	BmStreamNs,
	BmWork,        // read whose synchronization uploaded, copied an image or went through imported memory
	BmWorkNs,
	BmClean,       // read with nothing to do
	BmCleanNs,
	BmTexel,       //   of clean: formatted (texel) reads
	BmTexelNs,
	BmSlotHit,     //   of clean: same input and result as the slot's previous lookup (stored after no stream/image),
	BmSlotHitNs,   //   no buffer (un)registered in between
	BmSlotTexel,   //     of slot hits: texel
	BmSlotTexelNs,
	BmSlotDiff,    //   same slot input and buffer set, but another result (a memo would be wrong)
	BmRangeHit,    //   of clean: the same by (range, kind) in a 4096-entry direct-mapped table
	BmRangeHitNs,
	FbSlots,       // FindBuffers: buffer slots
	FbNs,
	FbClockNs,
	FbHit,         // same program, V# and resulting source as the slot's previous draw, buffer set unchanged
	FbHitNs,
	// KYTY_BIND_MEMO=2 (descriptors.cpp): slots the memo would keep, looked up anyway, and differences
	// ("PERF bindverify").
	BvFindChecked,
	BvFindDiffs,
	BvBindChecked,
	BvBindDiffs,
	BvBindMisses,  // plain-read slots the memo could not keep (key or epoch changed, or not stored)
	BvBindRaced,   // of checked: differed, but the CPU-dirty epoch moved during the lookup itself
	EmptyDispatches, // compute dispatches whose program is a lone s_endpgm (still recorded)
	Count
};

[[nodiscard]] bool Enabled() noexcept;
// KYTY_BIND_PROF=1 (measurement, default off; needs KYTY_PERF_STATS=1): times the binding phases;
// =2: only on the CP back thread (KYTY_CP_PIPELINE), so they add up against its back_busy.
[[nodiscard]] bool BindProfEnabled() noexcept;
// KYTY_BIND_PROF=1 or 2, on the CP back thread: the back-only phases (Back* counters).
[[nodiscard]] bool BackProfEnabled() noexcept;
// KYTY_SRT_PROF=1 (measurement, default off; needs KYTY_PERF_STATS=1): splits program lookups (walk,
// descriptor evaluation, specialization, permutation search), counts what changes between lookups and
// which resources they bind, and splits texture/sampler/buffer resolution ("PERF srtsplit" line).
[[nodiscard]] bool SrtProfEnabled() noexcept;
// KYTY_BIND_MEMO_STATS=1 (measurement, default off; needs KYTY_PERF_STATS=1), on the CP back thread.
[[nodiscard]] bool BindMemoStatsEnabled() noexcept;
// KYTY_TEX_INDEX_STATS=1 (measurement, default off; needs KYTY_PERF_STATS=1): texture search counters.
[[nodiscard]] bool TexIndexStatsEnabled() noexcept;
void               Add(Counter counter, uint64_t value) noexcept;
// GPU thread: marks the calling thread (wait attribution) and prints the report when due.
void               MarkGpuThread() noexcept;
[[nodiscard]] bool IsGpuThread() noexcept;
void               MaybeReport() noexcept;
// KYTY_BOUNDS_MODE=2 counters (Spirv::StorageBoundsCounter, host-mapped), reported with the stats.
void SetStorageBoundsCounters(const volatile uint32_t* counters) noexcept;
// A pipeline creation reported by VK_EXT_pipeline_creation_feedback (core in Vulkan 1.3).
void NoteGraphicsPipelineFeedback(bool driver_cache_hit, uint64_t duration_ns) noexcept;
void NoteTessPipeline(bool cache_miss, uint64_t duration_ns) noexcept;

// KYTY_FRAME_TIMES=<file> (measurement, default off): one line per presented frame with its
// steady-clock time in microseconds and the flip argument of the latest guest flip completed before
// it ("us arg"), after a "# start HH:MM:SS steady_us=N" header that ties the clock to wall time.
// Frame-time percentiles and stalls are computed offline; a game whose flip argument counts its
// simulation ticks gives windows in game progress instead of wall time.
void NotePresentedFrame() noexcept;
void NoteFlipArg(int64_t arg) noexcept;
// Smoothed interval between presented frames in microseconds (0 before the second frame).
[[nodiscard]] uint64_t RecentFrameUs() noexcept;
// Microseconds since the last presented frame (0 before the first one).
[[nodiscard]] uint64_t SincePresentUs() noexcept;

// KYTY_AB_PERIOD_FRAMES=N (measurement, default 0 = off): both arms of an A/B in one session. The
// arm changes every N presented frames in the order 0 1 1 0 (cancels a linear drift), and each
// KYTY_FRAME_TIMES line gets the arm of its frame as a third column. KYTY_AB_FLAG=<name> picks the
// option the arm drives (arm 0 = forced off, arm 1 = as configured); any other name only tags the
// frames (A/A). A driven option must be safe to change between two frames (no pipeline, shader or
// cache-key effect). True when `flag` is driven and the current arm is 0.
[[nodiscard]] bool AbOff(const char* flag) noexcept;
// AbOff without the flag name: the current arm is 0. For a hot caller that compared KYTY_AB_FLAG once.
[[nodiscard]] bool AbArmOff() noexcept;

// KYTY_COMPILE_LOG=<file> (diagnostic, default off): one line per shader registration, program
// translation miss and pipeline creation, each starting with a kind letter and its steady-clock time
// in microseconds (same clock and "# start" header as KYTY_FRAME_TIMES). Safe on any host thread.
[[nodiscard]] bool     CompileLogEnabled() noexcept;
[[nodiscard]] uint64_t SteadyUs() noexcept;
void                   CompileLogLine(const char* format, ...) noexcept;

// Draws and dispatches recorded (GPU thread, and the KYTY_CP_PIPELINE back thread), always counted:
// KYTY_IDLE_SUBMIT reads it (CommandScheduler::IdleSubmitDue).
inline std::atomic<uint64_t> t_work_recorded {0};
inline void                  NoteWork() noexcept {
    t_work_recorded.fetch_add(1, std::memory_order_relaxed);
}

// KYTY_BIND_PROF: set on the CP back thread while PrepareDrawRenderState resolves its targets.
inline thread_local bool t_target_prof = false;

class ScopedTimer {
public:
	ScopedTimer(Counter time, Counter count) noexcept: m_time(time), m_count(count) {
		if (Enabled()) {
			m_start = std::chrono::steady_clock::now();
			m_on    = true;
		}
	}
	explicit ScopedTimer(Counter time) noexcept: ScopedTimer(time, Counter::Count) {}
	~ScopedTimer() {
		if (!m_on) {
			return;
		}
		const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
		                    std::chrono::steady_clock::now() - m_start)
		                    .count();
		Add(m_time, static_cast<uint64_t>(ns));
		if (m_count != Counter::Count) {
			Add(m_count, 1);
		}
	}
	ScopedTimer(const ScopedTimer&)            = delete;
	ScopedTimer& operator=(const ScopedTimer&) = delete;

	// Timer that only runs when `on` (e.g. BindProfEnabled()).
	ScopedTimer(Counter time, bool on) noexcept: m_time(time), m_count(Counter::Count) {
		if (on) {
			m_start = std::chrono::steady_clock::now();
			m_on    = true;
		}
	}

private:
	Counter                               m_time;
	Counter                               m_count;
	std::chrono::steady_clock::time_point m_start {};
	bool                                  m_on = false;
};

} // namespace Libs::Graphics::PerfStats

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PERFSTATS_H_
