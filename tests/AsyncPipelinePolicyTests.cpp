#include "graphics/host_gpu/renderer/pipeline/asyncPipelinePolicy.h"
#include "graphics/host_gpu/renderer/cpEngagePolicy.h"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

namespace {

using Libs::Graphics::ASYNC_PIPELINE_NOT_SKIPPED;
using Libs::Graphics::ASYNC_PIPELINE_SKIP_FRAMES;
using Libs::Graphics::AsyncPipelineMaySkip;
using Libs::Graphics::AsyncPipelinePop;

// Jobs from 100 up stand for uncapped (tessellation) keys.
constexpr bool Uncapped(int job) {
	return job >= 100;
}

// Evaluated by the compiler too (clang-cl /Zs): the blocking keys, then capped skipped keys before uncapped ones,
// each in order.
constexpr bool CappedFirst() {
	std::vector<int> blocking {200, 3};
	std::vector<int> skipped {100, 1, 101, 2};
	std::vector<int> predicted {10};
	const int        order[] = {200, 3, 1, 2, 100, 101, 10};
	for (const int expected: order) {
		if (AsyncPipelinePop(blocking, skipped, predicted, Uncapped) != expected) return false;
	}
	return blocking.empty() && skipped.empty() && predicted.empty();
}
static_assert(CappedFirst(), "blocking keys must go first, capped skipped keys before uncapped ones");

// A target may be skipped from the frame after its first real draw, while it is drawn again within
// ASYNC_TARGET_STALE_FRAMES; after a longer gap it is new again.
constexpr bool TargetDrawnBefore() {
	using Libs::Graphics::ASYNC_TARGET_STALE_FRAMES;
	using Libs::Graphics::AsyncTargetDrawnBefore;
	using Libs::Graphics::AsyncTargetHistory;
	using Libs::Graphics::AsyncTargetNoteDrawn;
	AsyncTargetHistory target {};
	if (AsyncTargetDrawnBefore(target, 5)) return false;
	AsyncTargetNoteDrawn(target, 5);
	if (AsyncTargetDrawnBefore(target, 5) || !AsyncTargetDrawnBefore(target, 6)) return false;
	AsyncTargetNoteDrawn(target, 9);
	if (!AsyncTargetDrawnBefore(target, 9 + ASYNC_TARGET_STALE_FRAMES)) return false;
	const uint64_t later = 10 + ASYNC_TARGET_STALE_FRAMES;
	if (AsyncTargetDrawnBefore(target, later)) return false;
	AsyncTargetNoteDrawn(target, later);
	return !AsyncTargetDrawnBefore(target, later) && AsyncTargetDrawnBefore(target, later + 1);
}
static_assert(TargetDrawnBefore(), "only targets drawn in an earlier frame may be skipped");

// The previous frame's picture is cleared only at the start of a pass that cleared its depth in this frame, and only
// while draws into the target are being skipped.
constexpr bool StaleColorCleared() {
	using Libs::Graphics::AsyncColorIsStale;
	using Libs::Graphics::AsyncTargetHistory;
	using Libs::Graphics::AsyncTargetSkippedLately;
	constexpr uint64_t start = 100; // the last image write of the previous frame
	if (!AsyncColorIsStale(90, 105, start) || !AsyncColorIsStale(start, start + 1, start)) return false;
	if (AsyncColorIsStale(101, 105, start)) return false; // written in this frame before the depth clear (a compute fill)
	if (AsyncColorIsStale(107, 105, start)) return false; // written since the depth clear (an earlier draw)
	if (AsyncColorIsStale(90, 95, start)) return false;   // depth kept from an earlier frame
	if (AsyncColorIsStale(0, 105, start)) return false;   // write order not recorded
	AsyncTargetHistory target {};
	if (AsyncTargetSkippedLately(target, 0) || AsyncTargetSkippedLately(target, 7)) return false;
	target.last_skipped = 7;
	return AsyncTargetSkippedLately(target, 7) && AsyncTargetSkippedLately(target, 8) && !AsyncTargetSkippedLately(target, 9);
}
static_assert(StaleColorCleared(), "only a color left from the previous frame may be cleared");

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "AsyncPipelinePolicyTests: failed: %s\n", message);
		std::abort();
	}
}

} // namespace

int main() {
	uint64_t first = ASYNC_PIPELINE_NOT_SKIPPED;
	Check(AsyncPipelineMaySkip(first, 100) && first == 100, "the first skip did not start the cap");
	Check(AsyncPipelineMaySkip(first, 100), "a second draw in the same frame was refused");
	Check(AsyncPipelineMaySkip(first, 100 + ASYNC_PIPELINE_SKIP_FRAMES - 1),
	      "the last frame of the cap was refused");
	Check(!AsyncPipelineMaySkip(first, 100 + ASYNC_PIPELINE_SKIP_FRAMES), "the cap was not applied");
	Check(!AsyncPipelineMaySkip(first, 100 + 10 * ASYNC_PIPELINE_SKIP_FRAMES),
	      "a draw long after the cap was skipped");
	Check(first == 100, "a later skip moved the cap start");

	// A target baked once at a load (then only sampled) waits; memory reused long after by a new target
	// of the same format is new again.
	using Libs::Graphics::ASYNC_TARGET_STALE_FRAMES;
	using Libs::Graphics::AsyncTargetDrawnBefore;
	using Libs::Graphics::AsyncTargetNoteDrawn;
	Libs::Graphics::AsyncTargetHistory target {};
	Check(!AsyncTargetDrawnBefore(target, 900), "a never drawn target may be skipped");
	AsyncTargetNoteDrawn(target, 900);
	AsyncTargetNoteDrawn(target, 900);
	Check(!AsyncTargetDrawnBefore(target, 900), "a later draw of the target's first frame may be skipped");
	Check(AsyncTargetDrawnBefore(target, 901), "a target drawn in the previous frame waits");
	Check(AsyncTargetDrawnBefore(target, 900 + ASYNC_TARGET_STALE_FRAMES), "a recently drawn target waits");
	Check(!AsyncTargetDrawnBefore(target, 901 + ASYNC_TARGET_STALE_FRAMES), "a stale target may be skipped");
	AsyncTargetNoteDrawn(target, 3900);
	Check(!AsyncTargetDrawnBefore(target, 3900), "a reused target may be skipped in its first frame");
	Check(AsyncTargetDrawnBefore(target, 3901), "a reused target waits after its first frame");

	// KYTY_ASYNC_GEOMETRY_PASS: one new color target in a 3D pass that already runs; anything else waits.
	using Libs::Graphics::AsyncGeometryPassRuns;
	Check(AsyncGeometryPassRuns(2, 1, true, 256, true), "a new target of a running 3D pass made its draw wait");
	Check(!AsyncGeometryPassRuns(2, 0, false, 1024, true), "a 3D pass with only new targets may be skipped");
	Check(!AsyncGeometryPassRuns(2, 0, true, 1024, true), "a 3D pass with only new color targets may be skipped");
	Check(!AsyncGeometryPassRuns(2, 1, false, 1024, true), "a 3D pass with a new depth target may be skipped");
	Check(!AsyncGeometryPassRuns(1, 1, true, 1024, true), "a single-target pass may be skipped");
	Check(!AsyncGeometryPassRuns(2, 1, true, 255, true), "a pass into a small target may be skipped");
	Check(!AsyncGeometryPassRuns(2, 1, true, 1024, false), "a full-screen pass (no depth test or write) may be skipped");

	// KYTY_DRAW_LOOKUP_MEMO: a target is noted once per frame, frame 0 and key 0 included; targets that share a
	// slot are noted again, never lost.
	Libs::Graphics::AsyncTargetNotes notes;
	Check(!notes.Repeats(0, 0) && notes.Repeats(0, 0), "the first note of a target was skipped");
	Check(!notes.Repeats(0, 1), "a target was not noted in the next frame");
	for (uint64_t key = 1; key <= 1000; key++) {
		Check(!notes.Repeats(key << 16u, 7), "a target never noted passed as noted");
		Check(notes.Repeats(key << 16u, 7), "a second note in the frame was made");
	}

	uint64_t from_zero = ASYNC_PIPELINE_NOT_SKIPPED;
	Check(AsyncPipelineMaySkip(from_zero, 0) && from_zero == 0, "frame 0 was not a valid start");
	Check(!AsyncPipelineMaySkip(from_zero, ASYNC_PIPELINE_SKIP_FRAMES), "the cap from frame 0 was not applied");

	uint64_t tess = ASYNC_PIPELINE_NOT_SKIPPED;
	Check(AsyncPipelineMaySkip(tess, 7, true) && tess == 7, "an uncapped skip did not start the clock");
	Check(AsyncPipelineMaySkip(tess, 7 + 100 * ASYNC_PIPELINE_SKIP_FRAMES, true),
	      "an uncapped draw was refused past the cap");
	Check(!AsyncPipelineMaySkip(tess, 7 + ASYNC_PIPELINE_SKIP_FRAMES), "the cap was lost after uncapped skips");

	std::deque<int> blocking;
	std::deque<int> skipped {1, 2};
	std::deque<int> predicted {10, 11};
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 1, "the oldest skipped key was not first");
	skipped.push_back(3);
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 2, "a newer skipped key went ahead of an older one");
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 3, "a skipped key went after a predicted one");
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 10 && AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 11,
	      "the predicted keys were not taken in order");
	Check(skipped.empty() && predicted.empty(), "a pop left a job behind");

	// KYTY_ASYNC_TESS: an uncapped key waits behind capped ones queued after it, not behind predictions.
	skipped   = {100, 1};
	predicted = {10};
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 1, "an uncapped key went ahead of a capped one");
	skipped.push_back(2);
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 2, "a newer capped key waited behind an uncapped one");
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 100, "an uncapped key went after a predicted one");
	Check(AsyncPipelinePop(blocking, skipped, predicted, [](int) { return false; }) == 10, "the predicted key was lost");

	// A key a draw will wait for, queued last, goes ahead of the skipped keys; the skipped order is unchanged.
	skipped   = {100, 1};
	predicted = {10};
	blocking  = {20};
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 20, "a blocking key waited behind a skipped one");
	Check(AsyncPipelinePop(blocking, skipped, predicted, Uncapped) == 1, "a blocking key changed the skipped order");

	// KYTY_ASYNC_SHOWN_FIRST: keys still shown (tessellation ones once overdue) in first-skip order, then the
	// tessellation keys not overdue, then the keys no longer shown.
	using Libs::Graphics::ASYNC_PIPELINE_SHOWN_FRAMES;
	using Libs::Graphics::AsyncPipelineTurn;
	struct Key {
		int      id;
		bool     uncapped;
		bool     overdue;
		uint64_t last_skip;
	};
	constexpr uint64_t now = 1000;
	const auto         turn = [](const Key& key) { return AsyncPipelineTurn(key.uncapped, key.overdue, key.last_skip, now); };
	const uint64_t     gone = now - ASYNC_PIPELINE_SHOWN_FRAMES - 1;
	std::deque<Key>    none;
	std::deque<Key>    predicted_keys;
	std::deque<Key>    keys {{7, true, true, gone},  {5, false, true, gone},
	                         {4, true, false, now},  {1, false, false, gone + 1},
	                         {2, true, true, now},   {6, false, false, gone},
	                         {3, false, false, ASYNC_PIPELINE_NOT_SKIPPED}};
	for (const int expected: {1, 2, 3, 4, 5, 6, 7}) {
		Check(AsyncPipelinePop(none, keys, predicted_keys, turn).id == expected, "the skipped keys were not taken by turn");
	}
	Check(AsyncPipelineTurn(false, false, now + 1, now) == 0, "a key skipped in a frame the worker does not see yet waited");
	Check(AsyncPipelineTurn(true, true, gone, now) == 3 && AsyncPipelineTurn(true, true, now, now) == 0,
	      "a key shown again did not get its turn back");

	// Keys that expire together: one waits per guest frame, the others stay skipped.
	using Libs::Graphics::AsyncPipelineWaitAtCap;
	uint64_t last_wait = ASYNC_PIPELINE_NOT_SKIPPED;
	Check(AsyncPipelineWaitAtCap(last_wait, 0), "the first expired key did not wait");
	Check(!AsyncPipelineWaitAtCap(last_wait, 0), "a second expired key waited in the same frame");
	Check(AsyncPipelineWaitAtCap(last_wait, 1) && !AsyncPipelineWaitAtCap(last_wait, 1),
	      "the next frame did not let exactly one expired key wait");

	// KYTY_PS_EMIT_ASYNC: an emitted permutation is finished, a pending one skipped up to the cap, then waited.
	using Libs::Graphics::PsEmitDecide;
	using Libs::Graphics::PsEmitPending;
	uint64_t emit = ASYNC_PIPELINE_NOT_SKIPPED;
	Check(PsEmitDecide(false, false, emit, 50) == PsEmitPending::Wait && emit == ASYNC_PIPELINE_NOT_SKIPPED,
	      "a draw that cannot be skipped was skipped or started the cap");
	Check(PsEmitDecide(false, true, emit, 51) == PsEmitPending::Skip && emit == 51, "a pending emission was not skipped");
	Check(PsEmitDecide(false, true, emit, 51 + ASYNC_PIPELINE_SKIP_FRAMES - 1) == PsEmitPending::Skip,
	      "the last frame of the emission cap was refused");
	Check(PsEmitDecide(false, true, emit, 51 + ASYNC_PIPELINE_SKIP_FRAMES) == PsEmitPending::Wait,
	      "a pending emission was skipped past the cap");
	Check(PsEmitDecide(true, true, emit, 52) == PsEmitPending::Finish, "an emitted permutation was not finished");
	Check(PsEmitDecide(true, false, emit, 10'000) == PsEmitPending::Finish, "an emitted permutation waited");

	// CP pipeline engagement: the smoothed interval, or (stall trigger on) a frame running long.
	using Libs::Graphics::CpPipeline::EngagedFor;
	static_assert(EngagedFor(30'000, 0, 25'000, 0), "slow frames on average did not engage");
	static_assert(!EngagedFor(16'000, 5'000'000, 25'000, 0), "a long frame engaged with the stall trigger off");
	static_assert(EngagedFor(16'000, 150'000, 25'000, 100'000), "a stalled frame did not engage");
	static_assert(!EngagedFor(16'000, 99'000, 25'000, 100'000), "a frame shorter than the stall engaged");
	static_assert(!EngagedFor(16'000, 0, 25'000, 100'000), "engaged before the first present");
	// Default line: an 18 ms average (60 Hz with hitches) stays off, a CPU-bound scene averaging 21 ms stays on.
	using Libs::Graphics::CpPipeline::SlowFrameUs;
	static_assert(!EngagedFor(18'000, 0, SlowFrameUs, 0), "an 18 ms average engaged by default");
	static_assert(EngagedFor(21'000, 0, SlowFrameUs, 0), "a slow scene dipping under 25 ms disengaged by default");
	// CP queue full: the slot count, or the stall depth while stalled; the clock only from the slot count on.
	using Libs::Graphics::CpPipeline::QueueFull;
	int stall_reads = 0;
	const auto stalled = [&stall_reads] { stall_reads++; return true; };
	const auto running = [] { return false; };
	Check(!QueueFull(127, 128, 256, stalled) && stall_reads == 0, "the stall was read below the slot count");
	Check(QueueFull(128, 128, 256, running), "a full queue did not wait");
	Check(!QueueFull(200, 128, 256, stalled), "a stalled queue waited below the stall depth");
	Check(QueueFull(256, 128, 256, stalled), "a stalled queue ran past the ring");
	Check(QueueFull(32, 32, 256, running) && !QueueFull(31, 32, 256, running), "the base depth moved");

	// KYTY_PS_PREP_ASYNC: the worker's plan only for a program without a linked source; the worker's write
	// flag while the program is packed (the program is not read), the program's own otherwise.
	using Libs::Graphics::PsPrepTakesWorkerPlan;
	using Libs::Graphics::PsPrepWrites;
	Check(PsPrepTakesWorkerPlan(true, false), "a worker's plan was not taken");
	Check(!PsPrepTakesWorkerPlan(true, true), "a worker's plan replaced the plan of a linked source");
	Check(!PsPrepTakesWorkerPlan(false, false), "a missing worker plan was taken");
	int reads = 0;
	const auto program_writes = [&reads] { reads++; return true; };
	Check(!PsPrepWrites(true, false, program_writes) && reads == 0, "a packed program was read for its writes");
	Check(PsPrepWrites(true, true, program_writes) && reads == 0, "a worker's write flag was ignored");
	Check(PsPrepWrites(false, false, program_writes) && reads == 1, "the program's own writes were not read");

	// KYTY_PS_PREP_ASYNC over budget: plans go before ready programs; nothing under budget; no plan while full.
	using Libs::Graphics::PretranslateBudgetStep;
	using Libs::Graphics::PretranslateOverBudget;
	using Libs::Graphics::PsPrepExtractPlan;
	Check(PretranslateBudgetStep(100, 10, 100) == PretranslateOverBudget::None, "a pool at its budget shrank");
	Check(PretranslateBudgetStep(101, 10, 100) == PretranslateOverBudget::DropPlan, "a program went before a plan");
	Check(PretranslateBudgetStep(101, 0, 100) == PretranslateOverBudget::Evict, "a pool without plans kept growing");
	Check(PsPrepExtractPlan(true, false, 0, 0, 0), "a first translation got no plan");
	Check(!PsPrepExtractPlan(true, true, 0, 0, 0), "a plan was extracted for a full pool");
	Check(!PsPrepExtractPlan(false, false, 0, 0, 0), "a refill extracted a plan");
	// Untaken plans: the floor alone with no take, then 10 more per program taken; taken plans do not count.
	Check(PsPrepExtractPlan(true, false, 1023, 0, 0), "a plan under the floor was skipped");
	Check(!PsPrepExtractPlan(true, false, 1024, 0, 0), "plans kept coming with none taken");
	Check(PsPrepExtractPlan(true, false, 1033, 0, 1), "a program take did not raise the allowance");
	Check(!PsPrepExtractPlan(true, false, 1034, 0, 1), "one program take allowed more than 10 plans");
	Check(PsPrepExtractPlan(true, false, 1500, 500, 0), "taken plans counted as untaken");

	std::puts("AsyncPipelinePolicyTests: all cases passed");
	return 0;
}
