#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PERFSTATS_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PERFSTATS_H_

#include <atomic>
#include <chrono>
#include <source_location>
#include <span>
#include <string_view>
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
	CpEmptyWaitNs,
	CpEmptyWaitCount,
	CpBlockedWaitNs,
	CpBlockedWaitCount,
	CpBlockedWaitTimeouts,
	CpRetryAuthority,
	CpRetryMutation,
	CpPm4ReadLeaseReuses,
	CpMemoryWakeSignals,
	CpMemoryWakeReady,
	CpMemoryWakeSleeps,   // CP sleeps armed for a G unlock
	CpMemoryWakeSleepNs,
	CpMemoryWakeTimeouts,
	CpMemoryRetries,      // Reserved, with the two below: nothing adds to them and no report prints them.
	CpMemoryRetryHits,
	CpMemoryRetryNs,
	CpMemoryWakeScalarSleeps, // Of the armed sleeps, those after a WAIT_REG_MEM refused on G, their time
	CpMemoryWakeScalarNs,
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
	IdleRetirementReuses,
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
	// KYTY_SPEC_SHAPE_MEMO!=0 ("PERF specshape" line): program lookups and their time (table walk included) in the
	// off arm of KYTY_AB_FLAG; with the descriptor fields of the program's last lookup; with others.
	SpecShapeOff,
	SpecShapeOffNs,
	SpecShapeSame,
	SpecShapeSameNs,
	SpecShapeOther,
	SpecShapeOtherNs,
	SpecShapeTables,   //   of others: the plan has descriptor tables, never kept
	SpecShapeDiffs,    // KYTY_SPEC_SHAPE_MEMO=2: the rebuilt result or its permutation was another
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
	BufferSourceUploadBytes,
	// Uploads into cached buffers ("PERF uploadhead" line): groups recorded in place (one barrier
	// pair each); with KYTY_UPLOAD_HEAD, submissions with a head, uploads moved there (with their
	// copies and bytes), uploads left in place because an earlier command uses their bytes or after an
	// address reader, time of that decision and ranges noted. KYTY_UPLOAD_HEAD=2: uploads left in place
	// whose earlier use the recorded calls show too, and uploads the notes would have moved over one.
	UploadInPlaceGroups,
	UploadHeadSubmits,
	UploadHeadMoved,
	UploadHeadCopies,
	UploadHeadBytes,
	UploadHeadTouched,
	UploadHeadUnknown,
	UploadHeadNs,
	UploadHeadNotes,
	UploadHeadSeen,
	UploadHeadMissed,
	ImageSourceUploadBytes,
	GuestScopeImageSourceUploadBytes,
	GuestBufferStreamBytes,
	GuestBufferStreamCopies,
	GuestMappedReadUploadBytes,
	GuestImportedReadBytes,
	GuestImportedImageReadBytes,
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
	RiSlots,         // KYTY_TEXTURE_SLOT_MEMO: of RiKept, the slots that kept the previous draw's binding
	RiBatched,       // KYTY_TEXTURE_PREPASS: of RiKept, those whose image was replayed under the stage's one lock
	// KYTY_DRAW_LOOKUP_MEMO (shader.cpp, pipelineCache.cpp, "PERF drawlookup"): lookups the kept answers did
	// not serve, and with =2 kept answers that differed.
	DlShaderMisses,
	DlTargetMisses,
	DlFormatMisses,
	DlDiffs,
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
	GuestScopeFlushNs,
	GuestScopeTimelineNs,
	GuestScopeFenceNs,
	GuestScopePriorityNs,
	GuestScopeInvalidateNs,
	GuestScopeProtectNs,
	GuestDispatchCpuPrepareNs,
	GuestComputePlanHits,
	GuestComputePlanTranslations,
	GuestDispatchBatchNs,
	GuestScopePreflightNs,
	GuestScopeDrainNs,
	GuestDispatchAnchorsNs,
	GuestDispatchPublishNs,
	GuestDispatchPublishInitialRetireNs,
	GuestDispatchFillNs,
	GuestDispatchDmaNs,
	GuestDispatchCleanupNs,
	GuestScopeCleanupRetirementSkips,
	GuestScopeEntryRetirementReuses,
	GuestScopeExitRetirementReuses,
	GuestFlipEffectRetirementReuses,
	GuestFlipPrepareRetirementReuses,
	// Reserved: nothing adds to these counters and no report prints them.
	FlipNoDrainSkips,
	FlipNoDrainPrepareSkips,
	FlipNoDrainAdmissionNs,
	FlipNoDrainFallbackContext,
	FlipNoDrainFallbackPublication,
	FlipNoDrainFallbackThread,
	FlipNoDrainFallbackRecorder,
	FlipNoDrainFallbackImport,
	FlipNoDrainFallbackOperation,
	FlipNoDrainFallbackCapture,
	FlipNoDrainFallbackCallbacks,
	FlipNoDrainFallbackRoots,
	FlipNoDrainFallbackLabels,
	FlipNoDrainFallbackScope,
	FlipNoDrainFallbackNoWait,
	FlipNoDrainFallbackReadback,
	FlipNoDrainCheckDrains,
	FlipNoDrainCheckChanged,
	FlipNoDrainCheckDirty,
	FlipNoDrainCheckUncompared,
	GuestDispatchScopeSubmits,
	GuestDrawScopeSubmits,
	GuestOtherScopeSubmits,
	GuestCodeCaptureSubmits,
	GuestCodeCaptureRetirementReuses,
	GuestAcquireRetirementReuses,
	GuestReleaseRetirementReuses,
	GuestScalarRetirementReuses,
	GuestReleaseIrqRetirementReuses,
	GuestReleaseReusedIrqCallbacks,
	GuestReleaseClockIrqRetired,
	GuestReleaseClockIrqDrained,
	GuestDrawScopeRetirementReuses,
	GuestDrawReadbackInScope,
	GuestDrawFinishRetirementReuses,
	GuestReleaseDirectClockRetireNs,
	GuestReleaseDirectLabelRetireNs,
	GuestDmaProbeSubmits,
	CpBufferFlushSubmits,
	CpSliceRetirementReuses,
	SchedulerWaitSubmits,
	GuestDispatchBufferOnlyGroups,
	GuestDispatchBufferOnlyCopies,
	GuestDispatchBatchedReadbackCopies,
	GuestDispatchReusedReadbackBuffers,
	GuestDispatchBatchedDccChecks,
	GuestDispatchBatchedDccUpdates,
	GuestImageMirrorReuseBytes,
	GuestSampledSnapshotBytes,
	GuestSampledSnapshotReuseBytes,
	GuestImageReadbackSeedAvoidedBytes,
	GuestImageSingleMipReadbacks,
	GuestImageMirrorCompareRefused,
	// RenderExecutor::DispatchDirect by returned status, in DirectCpuStatus order (same entries as DispatchCount).
	DispatchDirectReady,
	DispatchDirectRetryMutation,
	DispatchDirectInvalidRange,
	DispatchDirectAccessDenied,
	DispatchDirectUnsupportedDomain,
	DispatchDirectCoherenceUnavailable,
	DispatchDirectRetryAuthority,
	DispatchIndirectEntries,    // DispatchIndirect returns nothing: entries only
	DrawBodyTrue,               // DrawIndexBody/DrawAutoBody results (same entries as DrawCount)
	DrawBodyFalse,
	// FEX watch bridge services that succeeded, by access (a refusal is fatal and named by its FEX_FAULT line).
	WatchServedLoad,
	WatchServedGpuStore,
	WatchServedStore,
	// Native publications and refusals by gate, guard trips (PERF native_biased). NativeRefuseScope and NativeGuardRegisteredClean
	// are counted; the others stay 0: nothing calls the publications of the remaining gates or adds to the remaining guards.
	NativeFaultScopeRetries,
	NativePublishFault,
	NativePublishScope,
	NativePublishScalar,
	NativePublishAliasRead,
	NativePublishSpan,
	NativeRefuseFault,
	NativeRefuseScope,
	NativeRefuseScalar,
	NativeRefuseAliasRead,
	NativeRefuseSpan,
	NativeGuardBackingRead,
	NativeGuardRegisteredClean,
	NativeGuardRawRead,
	NativeGuardStaleCopy,
	// Causes of those refusals: another GPU-modified image over a selected one, whatever the write order; a failed backing write;
	// a whole image download over newer bytes past the pages. These too stay 0. Nothing adds to NativeUnwatchable.
	NativeRefuseUnordered,
	NativeRefuseWriteFailed,
	NativeRefuseOverflow,
	NativeUnwatchable,
	// PM4 dispatch packets consumed by the CP loop, once per guest packet (a suspended packet counts when it completes),
	// and logical dispatch emissions (DebugCounters::Dispatches, mirrored): read against PERF entries' statuses.
	DispatchPacketsDirect,
	DispatchPacketsIndirect,
	DispatchEmits,
	// Printed (PERF native_dispatch), but nothing adds to these counters: they stay 0.
	NativeDispatchRouteNative,
	NativeDispatchRouteDirectCpu,
	NativeDispatchFallbackIndirect,
	NativeDispatchFallbackResident,
	NativeDispatchFallbackBorrowed,
	NativeDispatchFallbackPair,
	NativeDispatchFallbackDma,
	NativeDispatchFallbackRetained,
	NativeDispatchFallbackImage,
	NativeDispatchFallbackViews,
	NativeDispatchFallbackOverflow,
	NativeFaultLeaseRetries,
	NativeCaptureRetries,
	NativeBatchDrains,
	NativeBatchDrainNs,
	// Reserved: nothing adds to the counters down to X86DrawsTableFullNs and no report prints them.
	CpNoWaitGpuWaits,
	CpNoWaitGpuWaitNs,
	CpNoWaitCapturePending,
	CpNoWaitRetireReuses,
	CpNoWaitAcquireWriteback,
	CpNoWaitBlockServed,
	CpNoWaitBlockSpan,
	CpNoWaitBlockLease,
	CpNoWaitBlockOrder,
	CpNoWaitBlockDirty,
	CpNoWaitBlockRegistered,
	CpNoWaitBlockStore,
	CpNoWaitCaptureSkips,
	CpNoWaitBlockPrefix,
	CpNoWaitBlockBusy,
	CpNoWaitBlockWords,
	CpNoWaitDmaCopy,
	CpNoWaitDmaGds,
	X86AcquireSkipped,
	X86AcquirePartial,
	X86AcquireReuse,
	X86AcquireWouldSkip,
	X86AcquireWouldSkipNs,
	X86AcquireKeptGli,
	X86AcquireKeptGliNs,
	X86AcquireKeptOrder,
	X86AcquireKeptOrderNs,
	X86AcquireKeptSlice,
	X86AcquireKeptSliceNs,
	X86AcquireKeptBack,
	X86AcquireKeptBackNs,
	X86AcquireKeptCallbacks,
	X86AcquireKeptCallbacksNs,
	X86AcquireKeptRoots,
	X86AcquireKeptRootsNs,
	X86AcquireKeptHooks,
	X86AcquireKeptHooksNs,
	X86AcquireKeptUndownloadable,
	X86AcquireKeptUndownloadableNs,
	X86AcquireKeptMetadata,
	X86AcquireKeptMetadataNs,
	X86AcquireKeptUnregistered,
	X86AcquireKeptUnregisteredNs,
	X86AcquireKeptWatchLost,
	X86AcquireKeptWatchLostNs,
	X86AcquireKeptImported,
	X86AcquireKeptImportedNs,
	X86DrawsRead,
	X86DrawsReadNs,
	X86DrawsPages,
	X86DrawsServe,
	X86DrawsServeNs,
	X86DrawsChanged,
	X86DrawsChangedNs,
	X86DrawsUnread,
	X86DrawsUnreadNs,
	X86DrawsPartial,
	X86DrawsPartialNs,
	X86DrawsStack,
	X86DrawsStackNs,
	X86DrawsSealed,
	X86DrawsSealedNs,
	X86DrawsBusy,
	X86DrawsBusyNs,
	X86DrawsShared,
	X86DrawsSharedNs,
	X86DrawsImported,
	X86DrawsImportedNs,
	X86DrawsTableFull,
	X86DrawsTableFullNs,
	// x86_model bit 32 (fexGuest MembersEngineFlip): SetFlip member comparisons, memo hits, the import comparison time of the
	// misses, and misses by cause (no memo for this member, a sealed view of the member or of the principal changed, tables dirty
	// or unsealed). No report prints them. X86FlipWouldSkipNs and X86FlipMismatch are reserved: nothing adds to them.
	X86FlipMembers,
	X86FlipHit,
	X86FlipWouldSkipNs,
	X86FlipScanNs,
	X86FlipMissCold,
	X86FlipMissChanged,
	X86FlipMissDirty,
	X86FlipMismatch,
	// Reserved: nothing adds to the counters down to X86ScopeChecks and no report prints them.
	X86NoWaitOtherSubmits,
	X86NoWaitOtherWaits,
	X86NoWaitOtherWaitNs,
	X86NoWaitBlockSubmits,
	X86NoWaitBlockWaits,
	X86NoWaitBlockWaitNs,
	X86NoWaitRetireSubmits,
	X86NoWaitRetireWaits,
	X86NoWaitRetireWaitNs,
	X86NoWaitLabelSubmits,
	X86NoWaitLabelWaits,
	X86NoWaitLabelWaitNs,
	X86NoWaitCaptureSubmits,
	X86NoWaitCaptureWaits,
	X86NoWaitCaptureWaitNs,
	X86NoWaitAcquireSubmits,
	X86NoWaitAcquireWaits,
	X86NoWaitAcquireWaitNs,
	X86NoWaitScopeSubmits,
	X86NoWaitScopeWaits,
	X86NoWaitScopeWaitNs,
	X86NoWaitBlockScopes,
	X86NoWaitBlockScopeNs,
	X86TargetDraw,
	X86TargetDrawBytes,
	X86TargetDrawGpuBytes,
	X86TargetWhole,
	X86TargetWholeBytes,
	X86TargetWholeGpuBytes,
	X86TargetGpuWrite,
	X86TargetGpuWriteBytes,
	X86TargetGpuWriteGpuBytes,
	X86TargetOther,
	X86TargetOtherBytes,
	X86TargetOtherGpuBytes,
	X86TargetWould,
	X86TargetWouldBytes,
	X86TargetWouldGpuBytes,
	X86TargetServed,
	X86TargetServedBytes,
	X86TargetEndReadbackBytes,
	X86TargetEndResidentBytes,
	X86TargetEndKept,
	X86TargetRefuseNotDraw,
	X86TargetRefuseNotSimple,
	X86TargetRefuseViews,
	X86TargetRefuseBuffer,
	X86TargetRefuseWriteBack,
	X86TargetRefuseLocked,
	X86TargetRefuseCapture,
	X86TargetRefuseNoImage,
	X86TargetRefuseImages,
	X86TargetRefuseShape,
	X86TargetRefuseLinks,
	X86TargetRefuseMetadata,
	X86TargetRefuseCpuDirty,
	X86TargetRefuseSurface,
	X86TargetRefuseUntracked,
	X86TargetRefuseUndownloadable,
	X86TargetRefuseCmaskClear,
	X86DepthZ,
	X86DepthZBytes,
	X86DepthZGpuBytes,
	X86DepthS,
	X86DepthSBytes,
	X86DepthSGpuBytes,
	X86DepthWould,
	X86DepthWouldBytes,
	X86DepthWouldGpuBytes,
	X86DepthServed,
	X86DepthServedBytes,
	X86DepthEndKept,
	X86DepthEndResidentBytes,
	X86DepthEndReadbackBytes,
	X86DepthCaptureSkippedBytes,
	X86DepthRefuseNotEligible,
	X86DepthRefuseViews,
	X86DepthRefuseBuffer,
	X86DepthRefuseCapture,
	X86DepthRefuseWriteBack,
	X86DepthRefuseLocked,
	X86DepthRefuseNoImage,
	X86DepthRefuseImages,
	X86DepthRefuseShape,
	X86DepthRefuseMetadata,
	X86DepthRefuseCpuDirty,
	X86DepthRefuseUntracked,
	X86DepthRefuseUndownloadable,
	X86DepthRefuseSurface,
	X86DepthRefuseStencilPair,
	X86DepthRefuseKeepLost,
	X86LabelServed,
	X86LabelServedCpuDirty,
	X86LabelBlocks,
	X86LabelPathNs,
	X86LabelSubmits,
	X86LabelWaits,
	X86LabelWaitNs,
	X86LabelViewAlias,
	X86LabelViewStore,
	X86LabelThread,
	X86LabelTexture,
	X86LabelLock,
	X86LabelOwner,
	X86LabelImported,
	X86LabelGpuDirty,
	X86LabelPublish,
	X86LabelBacking,
	X86ScopePacketEntryWaits,
	X86ScopePacketEntryNs,
	X86ScopePacketEntryTimelineNs,
	X86ScopePacketRetireWaits,
	X86ScopePacketRetireNs,
	X86ScopePacketRetireTimelineNs,
	X86ScopePacketExitWaits,
	X86ScopePacketExitNs,
	X86ScopePacketExitTimelineNs,
	X86ScopeDispatchWaits,
	X86ScopeDispatchNs,
	X86ScopeDispatchTimelineNs,
	X86ScopeDrawWaits,
	X86ScopeDrawNs,
	X86ScopeDrawTimelineNs,
	X86ScopePublishWaits,
	X86ScopePublishNs,
	X86ScopePublishTimelineNs,
	X86ScopeOtherWaits,
	X86ScopeOtherNs,
	X86ScopeOtherTimelineNs,
	X86ScopeAdmitted,
	X86ScopeServedEntry,
	X86ScopeServedRetire,
	X86ScopeServedExit,
	X86ScopeWouldWaits,
	X86ScopeWouldWaitNs,
	X86ScopePrereq,
	X86ScopeForm,
	X86ScopeOrder,
	X86ScopeBack,
	X86ScopeRoots,
	X86ScopeHooks,
	X86ScopeUnwatched,
	X86ScopeRegistered,
	X86ScopeDirty,
	X86ScopeWriteback,
	X86ScopePublish,
	X86ScopeCallbacks,
	X86ScopeChecks,
	// Reserved: nothing adds to the first ten, nothing calls BufferCache::NoteGpuWriteRefusal, which adds to the refusals by gate
	// (in the order of its names), and no report prints them.
	X86GpuWriteReadbacks,
	X86GpuWriteReadbackBytes,
	X86GpuWriteServedBytes,
	X86GpuWriteImportNs,
	X86GpuWriteWouldBytes,
	X86GpuWriteStagingBytes,
	X86GpuWriteStagingReadNs,
	X86GpuWritePublishNs,
	X86GpuWriteRestDrawEndBytes,
	X86GpuWriteRestBufferBytes,
	X86GpuWriteRefuseWriter,
	X86GpuWriteRefuseLateRead,
	X86GpuWriteRefuseCapture,
	X86GpuWriteRefuseReadback,
	X86GpuWriteRefuseImporter,
	X86GpuWriteRefusePageWord,
	X86GpuWriteRefusePublish,
	X86GpuWriteRefuseShape,
	X86GpuWriteRefuseBacking,
	X86GpuWriteRefuseImport,
	X86GpuWriteRefuseWriteFailed,
	// Guest WRITE_DATA (CommandProcessor::WriteData), entries and time per path: the ordinary immediate dword, the PM4 prefix
	// (WritePm4Prefix commit, retries included), a dword sent to WriteGuestDirectPacket (off the root words of a PM4 page, or a
	// resumed packet), a block of several dwords, and the DirectGuestBits bit 128 store. No report prints them.
	WriteDataPlain,
	WriteDataPlainNs,
	WriteDataPrefix,
	WriteDataPrefixNs,
	WriteDataPacket,
	WriteDataPacketNs,
	WriteDataBlock,
	WriteDataBlockNs,
	WriteDataDirect,
	WriteDataDirectNs,
	// NativeYieldRefusal can call NoteResidentSuspensionGuest, but no path reaches NativeYieldRefusal in this build. These
	// counters stay zero and are not reported.
	ResidentSuspensionMax,
	ResidentRecaptureRead,
	// Read recaptures by consumer and by producer (NoteReadRecapture), which runs only when CancelGpuCodePreparation returns true:
	// it never does, so they stay 0. No report prints them.
	ResidentReadCommands,
	ResidentReadRuntimeUnmap,
	ResidentReadThreadRun,
	ResidentReadFault,
	ResidentReadTargeted,
	ResidentReadBuffer,
	ResidentReadWake,
	ResidentReadOther,
	// RenderContext::NativeLastResort by outcome: nothing reaches it, so they stay 0. No report prints them.
	ResidentLastResortContention,
	ResidentLastResortOverflow,
	ResidentLastResortOther,
	ResidentLastResortSkipped,
	ResidentLastResortFailed,
	// Code recaptures: total, and the most one request reached in the window. No report prints them.
	ResidentRecaptures,
	ResidentRecaptureMax,
	// RenderContext::NativeYieldRefusal suspensions. No path reaches NativeYieldRefusal in this build. This counter stays zero
	// and is not reported.
	ResidentYieldRetries,
	// Printed (PERF cp_wait), but nothing adds to these counters: they stay 0.
	CpRegistryRetaken,
	CpRegistryRetakeOut,
	// DirectGuestBits bit 1: CP register tables served by the direct double copy; direct copies that faulted, or whose two
	// copies differed, and took the current path. They stay 0 while no view admits that copy (Common::GuestMemory). Nothing adds
	// to Mismatch and Uncompared.
	DirectCxServed,
	DirectCxFault,
	DirectCxTorn,
	DirectCxMismatch,
	DirectCxUncompared,
	// DirectGuestBits bit 2, same meanings for the CP's PM4 packets (Pm4Execution::SnapshotGuestPacket).
	DirectPm4Served,
	DirectPm4Fault,
	DirectPm4Torn,
	DirectPm4Mismatch,
	DirectPm4Uncompared,
	// DirectGuestBits bit 4, draw code captures (SnapshotGpuCodeSet): served by the direct double copy, or faulted or torn direct
	// copies that took the current path. They stay 0 as those of bit 1. Nothing adds to Mismatch and Uncompared.
	DirectCodeServed,
	DirectCodeFault,
	DirectCodeTorn,
	DirectCodeMismatch,
	DirectCodeUncompared,
	// Direct copies not attempted because a DirectCpu access was live, a mutation pending, another CPU view mapped the code, a page
	// was not clean or a try failed (DirectCodeSoleRefused). Nothing adds to the first two.
	DirectCodeUnretired,
	DirectCodeRetireFallback,
	DirectCodeSoleRefused,
	// DirectGuestBits bit 8: Align, Publication, Scope, Import and Dirty name the refusals DirectGuestScalarRefusal returns to its
	// callers, which count them elsewhere. Printed (PERF direct_guest), but nothing adds to any of these counters.
	DirectScalarServed,
	DirectScalarAdmitted,
	DirectScalarCached,
	DirectScalarFault,
	DirectScalarAlign,
	DirectScalarLabels,
	DirectScalarPublication,
	DirectScalarScope,
	DirectScalarImport,
	DirectScalarDirty,
	DirectScalarBusy,
	DirectScalarAlias,
	// Bit 8, WAIT_REG_MEM and COND_EXEC values read in place; reads refused by those conditions; faulted or torn reads. The served
	// and faulted ones stay 0 as those of bit 1. Nothing adds to Mismatch and Uncompared.
	DirectReadWaitServed,
	DirectReadCondServed,
	DirectReadRefused,
	DirectReadFault,
	DirectReadMismatch,
	DirectReadUncompared,
	// DirectGuestBits bit 128. DirectPrefix*: printed (PERF direct_cpmem), but nothing adds to them. DirectWrite*, one-dword
	// WRITE_DATA: stored through the guest view; refused because the bytes cover a word of the root the CP can still read
	// (expected 0: Acquire refuses them first), by the order or scope conditions of bit 8 (queued publication, scope or capture,
	// import), GPU-only bytes, a view (more than one CPU view, a cache registered on the bytes, or a store not attempted), or a
	// fault on the store; of the served, those on already consumed words of the root. Nothing adds to DirectWriteAdmitted.
	DirectPrefixServed,
	DirectPrefixAdmitted,
	DirectPrefixWords,
	DirectPrefixOrder,
	DirectPrefixDirty,
	DirectPrefixView,
	DirectPrefixFault,
	DirectPrefixConsumed,
	DirectWriteServed,
	DirectWriteAdmitted,
	DirectWriteWords,
	DirectWriteOrder,
	DirectWriteDirty,
	DirectWriteView,
	DirectWriteFault,
	DirectWriteConsumed,
	// Bit 128 guest ACQUIRE_MEM: left unretired; kept for its GL2 writeback form; refused (instruction cache invalidation, or the
	// order, scope or import conditions of bit 8); retirements (Finish) run. Nothing adds to DirectAcquireAdmitted.
	DirectAcquireSkipped,
	DirectAcquireWriteback,
	DirectAcquireAdmitted,
	DirectAcquireRefused,
	DirectAcquireFinish,
	// Printed (PERF direct_guest), but nothing adds to these counters: no draw takes the direct route.
	DirectDrawServed,
	DirectDrawPending,
	DirectDrawAdmitContext,
	DirectDrawAdmitPublication,
	DirectDrawAdmitThread,
	DirectDrawAdmitRecorder,
	DirectDrawAdmitImport,
	DirectDrawAdmitOperation,
	DirectDrawAdmitCapture,
	DirectDrawAdmitCallbacks,
	DirectDrawFallbackCode,
	DirectDrawFallbackTables,
	DirectDrawFallbackRoute,
	DirectDrawFallbackSrt,
	DirectDrawFallbackBody,
	DirectDrawCheckAdmitted,
	DirectDrawCheckWould,
	DirectDrawCheckMismatch,
	DirectDrawCheckUncompared,
	DirectDrawCheckTablesMismatch,
	DirectDrawCheckSrtMismatch,
	DirectDrawCheckTablesCompared,
	DirectDrawCheckSrtCompared,
	// Direct draw route (SnapshotGpuCodeDirect, DirectGuestReadSet), down to DirectSoleAccessLast but for SrtThrow*: no draw takes
	// it, so they stay 0, and no report prints them. Reads refused, by kind (DirectReadKind) then reason (DirectRefuse), nine each.
	DirectRefuseFirst,
	DirectRefuseLast=DirectRefuseFirst+4*9-1,
	// The generation and sole refusals above by site (all kinds): the memory operation mutex in shared try, the VirtualRanges
	// mutex in try, a pending transaction or other; a live DirectCpu access, a pending mutation, the VirtualRanges or the
	// PhysicalMemory mutex in try, other. The bounded generation reads that waited, and their time; the sole verdicts served by
	// the memo or computed. Nothing adds to DirectSoleMemoMismatch.
	DirectGenShared,
	DirectGenVirtual,
	DirectGenOther,
	DirectGenWaited,
	DirectGenWaitNs,
	DirectSoleLive,
	DirectSolePending,
	DirectSoleVirtual,
	DirectSolePhysical,
	DirectSoleOther,
	DirectSoleRemembered,
	DirectSoleComputed,
	DirectSoleMemoMismatch,
	// A draw body's SRT walk under the context lock that threw its replay, by the read status: denied (GPU-only), retry, other.
	// No report prints them.
	SrtThrowDenied,
	SrtThrowRetry,
	SrtThrowOther,
	// Stages whose seal deferred its VM generation read past the body (the locked try missed a lock), and the deferrals proven
	// after the draw was recorded, by the generation unchanged or by a reread equal and sealed.
	SrtBodyGenDeferred,
	SrtBodyGenLateOk,
	SrtBodyGenLateReread,
	// ... and those ProveDeferredBodyGenerationLocked, which nothing calls, proves or refuses under the context lock.
	SrtBodyGenEarlyOk,
	SrtBodyGenEarlyRefused,
	// Count one disjoint verdict if live accesses exist and none overlaps. Record the first overlapping access kind, or the
	// first live kind if all are disjoint.
	DirectSoleLiveDisjoint,
	DirectSoleAccessFirst,
	DirectSoleAccessLast=DirectSoleAccessFirst+10,
	// Reserved: nothing adds to the counters down to DirectBodyMetadataRead and no report prints them.
	DirectBodyFallbackAfterReplay,
	DirectBodyFallbackStorage,
	DirectBodyFallbackBinding,
	DirectBodyFallbackMsaa,
	DirectBodyFallbackMetadata,
	DirectBodyFallbackTarget,
	DirectBodyFallbackOther,
	DirectBodyFallbackFalse,
	InPlaceTablesServed,
	InPlaceTablesRefused,
	InPlaceTablesAdmit,
	InPlaceTablesCheck,
	DirectBodyTargetFirst,
	DirectBodyTargetLast=DirectBodyTargetFirst+11,
	DirectBodyMetadataStage,
	DirectBodyMetadataChanged,
	DirectBodyMetadataRead,
	// The verdict memo of SingleCpuGpuView: no caller asks for it (remember), so they stay 0. No report prints them.
	DirectTargetViewRemembered,
	DirectTargetViewComputed,
	DirectTargetViewWould,
	DirectTargetViewCompared,
	DirectTargetViewMismatch,
	// Reserved: nothing adds to the counters down to DrawRetryFixTablesBusy and no report prints them.
	DrawMemoKeysHit,
	DrawMemoKeysMiss,
	DrawMemoKeysVm,
	DrawMemoKeysVerdict,
	DrawMemoKeysKept,
	DrawMemoKeysErased,
	DrawMemoKeysNotes,
	DrawMemoKeysWhole,
	DrawMemoKeysRingLapped,
	DrawMemoKeysStale,
	DrawMemoKeysStaleNative,
	DrawMemoCheckCompared,
	DrawMemoCheckMismatch,
	DrawMemoCheckUncompared,
	DrawMemoTablesResumed,
	DrawMemoTablesKept,
	DrawMemoTablesCheckCompared,
	DrawMemoTablesCheckMismatch,
	DrawMemoTablesCrossSame,
	DrawMemoTablesCrossDiffer,
	DrawKeyGenSkip,
	DrawKeyGenProven,
	DrawKeyGenSampled,
	DrawKeyGenMismatch,
	DrawKeyGenErased,
	DrawKeyGenUnproven,
	DrawKeyGenVm,
	DrawKeyGenGpu,
	DrawKeyGenCpuWritable,
	DrawKeyGenBusy,
	DrawKeyGenFallback,
	DrawKeyGenVerdict,
	DrawRetryFixShared,
	DrawRetryFixOperationBusy,
	DrawRetryFixTablesBusy,
	// Printed (PERF submit_causes), but nothing adds to these counters: they stay 0.
	GuestCodeCaptureRetireSkips,
	GuestCodeCaptureRetireSkipFallbacks,
	// Reserved: nothing adds to these counters and no report prints them.
	ResidentMetadataBusy,
	// ResidentMachCopy counts retries after MemoryInterval, copies successful on retry and final failures. No report prints
	// these counters.
	ResidentKernelCopyServed,
	ResidentKernelCopyRetried,
	ResidentKernelCopyRefused,
	// Reserved: nothing adds to these counters and no report prints them.
	PrepReuseSkipped,
	PrepReuseRetried,
	PrepReuseReadmitted,
	PrepReuseRecorded,
	PrepReuseVerifyChecked,
	PrepReuseVerifyDiffs,
	FlipMembersHeaderViews,
	FlipMembersHeaderViewsNs,
	FlipMembersHeaderPublication,
	FlipMembersHeaderPublicationNs,
	FlipMembersOutputViews,
	FlipMembersOutputViewsNs,
	FlipMembersFinal,
	FlipMembersFinalNs,
	FlipMembersReuses,             // printed, but nothing adds to it
	FlipMembersRevalidations,
	HtileReuseFirstReads,          // to HtileReuseDecodeNs: printed when not 0, but nothing adds to them
	HtileReuseHits,
	HtileReuseGeneration,
	HtileReuseWriter,
	HtileReuseAuthority,
	HtileReuseBytes,
	HtileReuseUnavailable,
	HtileReuseRetry,
	HtileReuseReadFailed,
	HtileReuseQualifyNs,
	HtileReuseCopyNs,
	HtileReuseDecodeNs,
	// The x86 model counters sit before CpWakeReleasePrefixArms: MaybeReport collects only up to it
	// (FlipMembersActivePhases with cp_wake_release), and the tail of the enum is never collected. No report prints them.
	// X86ModelCpRead: GPU-thread read leases, by class in adjacent pairs (scalar, PM4 span): evaluated (tried), held shared, shared
	// try refused (miss). Then the tables try missed under a shared hold, and the capture generation reads (evaluated, refused
	// under the shared try). Nothing adds to Would and Both.
	X86CpReadTried,
	X86CpReadTriedSpan,
	X86CpReadWould,
	X86CpReadWouldSpan,
	X86CpReadBoth,
	X86CpReadBothSpan,
	X86CpReadShared,
	X86CpReadSharedSpan,
	X86CpReadMiss,
	X86CpReadMissSpan,
	X86CpReadTablesMiss,
	X86CpGenTried,
	X86CpGenWould,
	X86CpGenMiss,
	// X86ModelVmRead, by reader class in this order (wait-word list edits, fiber checks): calls, acquisitions that took 1 us or
	// more, nanoseconds to acquire; nothing adds to Would. Then the fiber checks made inside an unescalated guard of their own thread.
	X86VmWaitWordCalls,
	X86VmWaitWordBlocked,
	X86VmWaitWordNs,
	X86VmWaitWordWould,
	X86VmQueryCalls,
	X86VmQueryBlocked,
	X86VmQueryNs,
	X86VmQueryWould,
	X86VmQueryGuarded,
	// Reserved: nothing adds to these counters and no report prints them.
	X86HtileRoutes,
	X86HtileServed,
	X86HtileWould,
	X86HtileWouldBytes,
	X86HtileWouldNs,
	X86HtileMismatch,
	X86HtileSetRead,
	X86HtileSetMaterialized,
	X86HtileLastPassed,
	X86HtileLastRefused,
	X86HtileRefuseAbsent,
	X86HtileRefuseVm,
	X86HtileRefuseUnarmed,
	X86HtileRefuseTick,
	X86HtileRefuseDirty,
	X86HtileRefuseCover,
	X86HtileRefuseLabel,
	// PhysicalMemory::FindMappings walks, all threads, by caller class in adjacent pairs (calls, nanoseconds):
	// DirectCpuLease::Qualify, CpuGpuReadViewWhole, any other. Then the X86ModelFindMemo memo: answers served, misses, stale slots
	// (same key, a count moved), answers kept, walks left unpublished (never kept). Nothing adds to Mismatch and Raced.
	X86FindQualifyCalls,
	X86FindQualifyNs,
	X86FindViewCalls,
	X86FindViewNs,
	X86FindOtherCalls,
	X86FindOtherNs,
	X86FindHit,
	X86FindMiss,
	X86FindStale,
	X86FindStored,
	X86FindUnpublished,
	X86FindMismatch,
	X86FindRaced,
	// Reserved: nothing adds to these counters and no report prints them.
	X86RootsAcquireRetired,
	X86RootsAcquireLive,
	X86RootsAcquireOpen,
	X86RootsAcquireCap,
	X86RootsScopeRetired,
	X86RootsScopeLive,
	X86RootsScopeOpen,
	X86RootsScopeCap,
	X86RootsAcquireDepth,
	X86RootsConflicts,
	X86RootsConflictWaits,
	X86RootsConflictWaitNs,
	X86RootsConflictRefused,
	// x86_model bit 262144: slow shared holds (a wait for the writer flag) and their nanoseconds, nested shared holds of one
	// thread, exclusive drains of the readers, those that waited 1 us or more and their nanoseconds, guards blocked on the mutex
	// and their nanoseconds, the part whose holder was a guard and its nanoseconds, threads that found no free slot. The holder kind is
	// sampled after a failed try and may change before acquisition. Nothing adds
	// to X86GSharedCalls and X86GGuards.
	X86GSharedCalls,
	X86GSharedSlow,
	X86GSharedSlowNs,
	X86GNested,
	X86GDrains,
	X86GDrainWaits,
	X86GDrainNs,
	X86GGuards,
	X86GGuardBlocked,
	X86GGuardBlockedNs,
	X86GGuardByGuard,
	X86GGuardByGuardNs,
	X86GOverflow,
	CpWakeReleasePrefixArms,
	CpWakeReleaseGenerationArms,
	CpWakeReleaseReadArms,
	CpWakeReleaseWakes,
	CpWakeReleaseDeadlines,
	CpWakeReleaseFallbackWaits,
	CpWakeReleaseAfterSamples,
	CpWakeReleaseAfterNs,
	// Fallback waits (no ticket, the two early retries spent), by class in groups of four (waits, ns, first waits, first ns):
	// prefix, generation, read when every non-empty head waits on that one motive, else mixed. "first" = first fallback since
	// the last progress or idle. Then the rearmed tickets, their delivered wakes, their expiries.
	CpWakeReleaseFallbackPrefixWaits,
	CpWakeReleaseFallbackPrefixNs,
	CpWakeReleaseFallbackPrefixFirstWaits,
	CpWakeReleaseFallbackPrefixFirstNs,
	CpWakeReleaseFallbackGenerationWaits,
	CpWakeReleaseFallbackGenerationNs,
	CpWakeReleaseFallbackGenerationFirstWaits,
	CpWakeReleaseFallbackGenerationFirstNs,
	CpWakeReleaseFallbackReadWaits,
	CpWakeReleaseFallbackReadNs,
	CpWakeReleaseFallbackReadFirstWaits,
	CpWakeReleaseFallbackReadFirstNs,
	CpWakeReleaseFallbackMixedWaits,
	CpWakeReleaseFallbackMixedNs,
	CpWakeReleaseFallbackMixedFirstWaits,
	CpWakeReleaseFallbackMixedFirstNs,
	CpPrefixRearmArms,
	CpPrefixRearmWakes,
	CpPrefixRearmDeadlines,
	FlipMembersActivePhases,
	FlipMembersInactivePhases,
	FlipMembersModeSwitches,
	Count
};

[[nodiscard]] bool Enabled() noexcept;
enum class RefClockPath : uint8_t { Immediate, AfterRetire, Prefix };
enum class RenderExtent : uint8_t { Viewport, Scissor, RenderArea };
void NoteRefClock(RefClockPath path, uint64_t latency_ns) noexcept;
void NoteRenderExtent(RenderExtent kind, uint32_t width, uint32_t height) noexcept;
// Direct draw route: what a direct read (draw code, vertex tables, SRT walk) was refused by: the VM generation (its
// locks in try or a pending VM transaction), the shader map (try, entry, size, owner after), the DirectCpu tables in try, the
// sole view (a live access, a pending mutation, another view, the storage shape), clean pages, a faulted copy, a torn copy,
// bytes or generation changed at the seal, anything else. Only under KYTY_PERF_STATS: counted (DirectRefuseFirst.., printed by
// no report), and at most 4 of each kind and reason, 32 in all, named on stderr (DIRECT_DRAW_REFUSAL).
enum class DirectReadKind : uint8_t { Code, Tables, Srt, Body };
enum class DirectRefuse : uint8_t { Generation, Map, Tables, Sole, Clean, Fault, Torn, Changed, Other };
void NoteDirectRefusal(DirectReadKind kind, DirectRefuse reason, const char* site, uint64_t address) noexcept;
[[nodiscard]] constexpr bool GuestComputeFlowEnabled() noexcept { return false; } // the compute flow trace: off in every build
void GuestComputeFlow(char event, uint64_t physical, uint64_t size, unsigned detail, uint64_t context = 0,
                      std::span<const uint32_t> words = {}) noexcept;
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
// GPU thread only: the counter since the start, the windows already reported included.
[[nodiscard]] uint64_t Total(Counter counter) noexcept;
// Keeps the largest value seen in the window.
void               Max(Counter counter, uint64_t value) noexcept;
void               NoteSubmitOrigin(std::source_location origin, bool locally_retired_empty) noexcept;
struct CpWaitReason {
	std::string_view stage = "packet";
	std::string_view site;
	int opcode = -1;
	int status = -1;

	bool operator==(const CpWaitReason&) const noexcept = default;
};
void NoteCpBlockedWait(CpWaitReason reason, uint64_t ns, bool timed_out) noexcept;
// GPU thread: marks the calling thread (wait attribution) and prints the report when due.
void               MarkGpuThread() noexcept;
[[nodiscard]] bool IsGpuThread() noexcept;
// before_report(context) runs once the report is due, before its counters are collected and printed.
void               MaybeReport(void (*before_report)(void*) = nullptr, void* context = nullptr) noexcept;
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
// frames (A/A). "a,b,c" drives all three together. A driven option must be safe to change between two frames (no pipeline, shader or
// cache-key effect). True when `flag` is driven and the current arm is 0.
[[nodiscard]] bool AbOff(const char* flag) noexcept;
// KYTY_AB_FLAG names `flag`, whatever the arm. `flag` must be a string literal: its address is remembered.
[[nodiscard]] bool AbDrives(const char* flag) noexcept;
// `flag` is one of the comma-separated names of `list`.
[[nodiscard]] constexpr bool AbListNames(std::string_view list, std::string_view flag) noexcept {
	while (!list.empty()) {
		const auto end = list.find(',');
		if (list.substr(0, end) == flag) {
			return true;
		}
		list = end == std::string_view::npos ? std::string_view {} : list.substr(end + 1);
	}
	return false;
}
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

inline thread_local bool t_profile_guest_dispatch_scope = false;

class GuestDispatchProfileScope {
public:
	explicit GuestDispatchProfileScope() noexcept: m_previous(t_profile_guest_dispatch_scope) {
		t_profile_guest_dispatch_scope = BindProfEnabled();
	}
	~GuestDispatchProfileScope() { t_profile_guest_dispatch_scope = m_previous; }
	GuestDispatchProfileScope(const GuestDispatchProfileScope&) = delete;
	GuestDispatchProfileScope& operator=(const GuestDispatchProfileScope&) = delete;

private:
	bool m_previous;
};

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
		const auto end = std::chrono::steady_clock::now();
		const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end - m_start).count();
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
