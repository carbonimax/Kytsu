#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPIPELINE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPIPELINE_H_

#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/shader/recompiler/ir/ResourceSnapshot.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

// KYTY_CP_PIPELINE (default 1; 0 = off): pipelined command processor, slice 2.1 (direct graphics
// draws).
// The GPU thread (front) decodes PM4, keeps the registers and looks up the draw's programs (SRT
// walks); it then copies everything the rest of the draw reads into a DrawRecord: the registers, the
// draw arguments, the looked-up state and a copy of each stage's resource snapshot (the program
// cache rewrites its own copy at the next lookup). A host back thread executes the records in order:
// render targets, caches, bindings, pipelines, recording, i.e. everything that follows the program
// lookup. The front drains the queue (waits until the back is idle) before every packet that is not
// a register write or a direct draw, before running commands from other threads, before any submit
// or timeline wait of its own, before reading GPU-written memory and before faults it takes, so
// labels, EOP/RELEASE_MEM, waits and flips keep their order and their point in the stream.
// Dispatches, indirect draws whose records the GPU reads (see KYTY_QUEUE_INDIRECT_DRAWS below for the
// ones the GPU thread reads, and for indirect draw packets), draws that write memory outside
// predictable buffer bindings (see KYTY_QUEUE_WRITER_DRAWS below) and draws using the image heap run on the GPU thread as before,
// after a drain.
// Only the back holds the render mutex for a queued draw; the front's lookups use the program
// cache, which only the GPU thread touches, and the buffer tracker's own lock. A pixel permutation
// that the resolved targets reject is looked up again by the front (the back parks meanwhile).
// KYTY_CP_RECORD_THREAD stays a third stage: front and back are its producers in turn, never at once
// (the front drains before it records anything itself).
// The back thread is host-only: it never runs guest code nor touches guest TLS. Hand-over uses
// explicit acquire/release atomics (no reliance on x86 ordering).
// Modes: 0 = off (every draw runs on the GPU thread); 1 = back thread (default when the variable is
// unset); 2 = records executed inline on the GPU thread (checks that a record holds everything its
// draw reads, no concurrency). Any other value is off.
namespace Libs::Graphics::CpPipeline {

// KYTY_QUEUE_INDIRECT_DRAWS=2: SH register locations and values patched for one CPU-walk record.
struct WalkPatch {
	std::array<uint32_t, 4> location {};
	std::array<uint32_t, 4> value {};
	uint32_t                count = 0;
};

struct DrawRecord {
	bool             indexed = false;
	DrawIndexArgs    index_args;
	DrawAutoArgs     auto_args;
	HW::Context      registers;
	HW::UserConfig   user_config;
	HW::Shader       shaders;
	DrawRenderState  state;
	bool             guessed_single_sample = true;
	// KYTY_STREAM_REUSE: the stream packet epoch when the front queued the draw (StreamPacketEpoch).
	uint64_t packet_epoch = 0;
	// Vertex stages 0-2, then the pixel stage.
	std::array<ShaderRecompiler::IR::ResourceSnapshot, 4> snapshots;
	// Back -> front: the single-sample result of the draw's targets (guess feedback).
	bool     feedback_valid         = false;
	uint64_t feedback_ps_address    = 0;
	bool     feedback_single_sample = true;
	// Back -> front: program lookup again with this single-sample value.
	bool relookup_single_sample = true;
	// KYTY_QUEUE_INDIRECT_DRAWS=2: the user data the GPU thread patched for this CPU-walk record.
	WalkPatch walk_patch;
};

using ExecuteFn  = void (*)(void* context, DrawRecord& record);
using RelookupFn = void (*)(void* context, DrawRecord& record);
using FeedbackFn = void (*)(void* context, const DrawRecord& record);

[[nodiscard]] int Mode() noexcept;
// KYTY_CP_PIPELINE_MIN_FRAME_MS=M (default 19, 0 = always): mode 1 queues draws only while presented
// frames are at least M ms apart on average (PerfStats::RecentFrameUs), as the record thread does. At
// the display rate the GPU thread has time to spare and each hand-off only delays the submission.
[[nodiscard]] bool Engaged() noexcept;
// KYTY_CP_PIPELINE_STALL_MS=N (default 100, 0 = off): the frame being built has lasted N ms since the last
// present. Engaged() then queues draws whatever the average, and the back thread looks at the queued
// draws before each record (pipeline prefetch), not only at a pipeline miss; the queue then holds 256
// records instead of KYTY_CP_PIPELINE_SLOTS (default 128), so new pipelines are seen further ahead.
[[nodiscard]] bool Stalled() noexcept;
// Registered once by the renderer before the first record.
void Init(void* context, ExecuteFn execute, RelookupFn relookup, FeedbackFn feedback);

[[nodiscard]] bool IsBackThread() noexcept;
// GPU thread with the pipeline on (records may be queued).
[[nodiscard]] bool FrontActive() noexcept;
// No queued or running record (any thread; acquire).
[[nodiscard]] bool BackIdle() noexcept;
// Monotonic record counts: finished by the back (on the back thread, the index of the record it
// runs) and published by the front.
[[nodiscard]] uint64_t Finished() noexcept;
[[nodiscard]] uint64_t Published() noexcept;
// Back thread: a published record after the one it runs (Finished() < index < Published()); the
// front leaves it alone until the back is done with it.
[[nodiscard]] const DrawRecord& Queued(uint64_t index) noexcept;

// Front: wait until the back thread is idle. Inside a program lookup a back thread parked on a
// re-lookup request counts as idle (it touches nothing until the front serves it after the lookup).
void Drain() noexcept;
// Front: serves a pending re-lookup request (between packets, outside lookups).
void Poll() noexcept;
// Front: program lookups of pipelined draws (re-lookup requests are not served inside).
void SetInLookup(bool on) noexcept;
[[nodiscard]] bool InLookup() noexcept;

// Front: a free record (applies the guess feedback of finished ones), then publish it.
DrawRecord& Acquire() noexcept;
void        Publish() noexcept;

// Back thread (or inline mode): the record needs another program lookup; returns once done.
void RequestRelookup(DrawRecord& record) noexcept;

// ImageHeap::Acquire: inside a pipelined lookup, drains and calls the hook once (the renderer then
// runs the draw on the GPU thread); TakeHeapInline() tells and clears it.
using HeapFn = void (*)(void* context);
void               SetHeapHook(HeapFn hook) noexcept;
void               NoteHeapAcquire() noexcept;
[[nodiscard]] bool TakeHeapInline() noexcept;

// KYTY_QUEUE_WRITER_DRAWS (default 1): draws that write buffers from shaders. 0: inline after a drain.
//   1: queued like the other draws when every write goes through a buffer binding the lookup
//      resolved (no address writes, DMA, GDS, BDA table or fault buffer, finite descriptors). The
//      front keeps each queued writer's guest ranges until the back finishes it; a GPU-thread read
//      of such a range (SRT walker loads, GPU-dirty queries and synchronized reads) drains first,
//      and a walk that loaded one runs again. A drain inside a lookup that cannot finish the writer
//      (back parked on a re-lookup) marks the lookup stale: the draw looks up again after a full
//      drain. Hot-switchable (KYTY_AB_FLAG=queue_writer_draws): queued ranges keep being checked.
//   2: verify. Writers stay inline; their predicted ranges are checked against the ranges their
//      bindings mark written, and kept as shadow ranges until the next drain, counting the reads
//      and GPU-thread faults that would have met them ("PERF cpwriters ... verify").
[[nodiscard]] int  WriterDrawsMode() noexcept;
// Mode 1 and the A/B arm on: the front queues this writer draw.
[[nodiscard]] bool QueueWriterDraws() noexcept;
// Front: a guest range the record about to be published writes (shadow: the inline writer just run).
void NotePendingWrite(uint64_t address, uint64_t size, bool shadow) noexcept;
// Front, after a lookup: a read inside it met a writer the back could not finish (clears it).
[[nodiscard]] bool TakeStaleLookup() noexcept;
// Front: a guest page fault taken by the GPU thread (verify counts).
void NoteFrontFault(uint64_t address) noexcept;
// Verify mode, front: the ranges an inline writer is predicted to write, checked against the
// bindings it makes until EndVerifyDraw (null predicted = none expected).
void BeginVerifyDraw(const std::vector<std::pair<uint64_t, uint64_t>>* predicted) noexcept;
void EndVerifyDraw() noexcept;
// "PERF cpwriters" counts: a writer draw queued / run inline under verify.
void NoteWriterQueued() noexcept;
void NoteWriterVerified() noexcept;

// KYTY_PERF_STATS: what happened to the draws the front saw ("PERF cppipe" line).
enum class Stat : uint32_t {
	Queued,
	InlineHeap,
	InlineWrites,
	FallbackArgs,     // offset source, indirect, empty or debug dump
	FallbackTargets,  // metadata color operation, resolve or depth copy
	FallbackShaders,  // no valid vertex shader or topology
	FallbackFast,     // frames faster than KYTY_CP_PIPELINE_MIN_FRAME_MS
	Count
};
void Note(Stat stat) noexcept;
void Report(double seconds) noexcept;

// KYTY_QUEUE_INDIRECT_DRAWS (default 1; 0 = off): queues the draws of an indirect packet whose records the
// GPU thread read (one draw per record, its patched SGPRs in the record's register copy) like direct
// draws, and indirect draw packets do not drain (except while a GPU capture records): the handler
// checks the queued writers' ranges (ReadHazard) before it reads the records or the count, and a draw
// it does not queue (GPU-read records) drains first; empty records are skipped. Like the SRT walker's loads, a
// record that a still-queued draw writes through a render target, not a buffer binding, is not
// covered. Hot-switchable (KYTY_AB_FLAG=queue_indirect_draws).
// 2 = 1 plus verify: the back checks that each such record's register copy holds the user-data values
// the GPU thread patched for that record ("PERF cpindirect ... verify=checked/mismatches").
[[nodiscard]] bool QueueIndirectDraws() noexcept;
[[nodiscard]] bool VerifyIndirectDraws() noexcept;
// Front: the patches of the current CPU-walk record (filled by the PM4 side, taken by the queued draw).
WalkPatch& FrontWalkPatch() noexcept;
// Back: compares a record's register copy with its patches.
void CheckWalkPatch(const WalkPatch& patch, const HW::Shader& shaders) noexcept;

// KYTY_QUEUED_READS_SKIP (default 1, 0 = off): a queued draw's record does not get the guest ranges its lookup read
// (ResourceSnapshot::specialization_reads). On the back they only end a written buffer of unknown size
// (FindBuffers), and a draw with one is never queued (PredictDrawWrites). Hot-switchable
// (KYTY_AB_FLAG=queued_reads_skip).
[[nodiscard]] bool SkipQueuedReads() noexcept;
// KYTY_QUEUED_STATE_SWAP (default 1, 0 = off): a queued draw's record trades the memory of its stage snapshots with the
// program cache's (TradeSnapshot) instead of copying them: the next lookup of a program rewrites its snapshot
// whole. Re-lookups and draws the GPU thread runs still copy. Hot-switchable (KYTY_AB_FLAG=queued_state_swap).
// So a lookup must never keep a program's last lists: they may be another program's.
[[nodiscard]] bool SwapQueuedState() noexcept;
// KYTY_PERF_STATS ("PERF cpsnapshot" line), front: one stage snapshot handed to a record, the ranges in its
// read list, whether they were copied, and how many of its five other vectors were traded.
void NoteSnapshot(size_t reads, bool copied, uint32_t traded) noexcept;

// Verify: an indirect packet's count and records read without a drain, compared after one.
void NoteIndirectReadCheck(bool same) noexcept;

// KYTY_PERF_STATS ("PERF cpindirect" line): the draws left to the GPU thread for their arguments, by
// class. With KYTY_CP_INDIRECT_PROF=1 also the GPU-thread time of their fallback split into drain wait,
// program lookup and the rest, and the indirect packets' handler and drain times (timers on every
// fallback draw: measurement only, they slow the arm that falls back).
[[nodiscard]] bool IndirectProfEnabled() noexcept;
enum class ArgsClass : uint32_t { Dump, GpuRecords, GpuRefused, Walk, WalkEmpty, Empty, Count };
void NoteArgsFallback(ArgsClass c, uint64_t drain_ns, uint64_t lookup_ns, uint64_t rest_ns) noexcept;
// Indirect draw packets: records per packet, the handler's time and the drain before it.
void NoteIndirectPacket(uint32_t records, uint64_t handler_ns) noexcept;
void NoteIndirectPacketDrain(uint64_t ns) noexcept;

} // namespace Libs::Graphics::CpPipeline

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CPPIPELINE_H_
