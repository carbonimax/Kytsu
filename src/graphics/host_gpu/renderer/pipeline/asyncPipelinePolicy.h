#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_ASYNCPIPELINEPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_ASYNCPIPELINEPOLICY_H_

#include <cstdint>
#include <iterator>
#include <utility>

namespace Libs::Graphics {

// KYTY_ASYNC_PIPELINE: guest frames a draw may be skipped while its pipeline is created; then it
// waits like any miss. Bounds a hole (missing geometry) to ~1-2 s even when a creation backlog
// would keep a pipeline queued for much longer.
inline constexpr uint64_t ASYNC_PIPELINE_SKIP_FRAMES = 30;
inline constexpr uint64_t ASYNC_PIPELINE_NOT_SKIPPED = UINT64_MAX;

// `first_skip`: guest frame of the key's first skip (ASYNC_PIPELINE_NOT_SKIPPED: none yet, set to
// `frame`). True while a draw of the key may still be skipped at `frame`. `uncapped`
// (KYTY_ASYNC_TESS, default on, tessellation draws): skipped until created, as a creation of seconds made
// inline at the cap froze the draw thread for all of it.
[[nodiscard]] constexpr bool AsyncPipelineMaySkip(uint64_t& first_skip, uint64_t frame,
                                                  bool uncapped = false) {
	if (first_skip == ASYNC_PIPELINE_NOT_SKIPPED) {
		first_skip = frame;
	}
	return uncapped || frame - first_skip < ASYNC_PIPELINE_SKIP_FRAMES;
}

// Past the cap, whether the draw of a still queued key waits now: one key per guest frame does, the others stay
// skipped until a later frame or until a worker has created theirs. After a scene change dozens expire together,
// and creating them all in one frame froze it for seconds. `last_wait`: guest frame of the last such wait.
[[nodiscard]] constexpr bool AsyncPipelineWaitAtCap(uint64_t& last_wait, uint64_t frame) {
	if (last_wait == frame) {
		return false;
	}
	last_wait = frame;
	return true;
}

// KYTY_ASYNC_PIPELINE: guest frames after which a target not drawn since is taken as new: its
// memory may hold another target of the same format now (a level reusing a menu's memory).
inline constexpr uint64_t ASYNC_TARGET_STALE_FRAMES = 60;

// KYTY_ASYNC_PIPELINE: the first and last guest frames a draw was really drawn (not skipped) into one
// target subresource, since it was last taken as new.
struct AsyncTargetHistory {
	uint64_t first_drawn = ASYNC_PIPELINE_NOT_SKIPPED;
	uint64_t last_drawn  = 0;
	// Guest frame of the last skipped draw into it (ASYNC_PIPELINE_NOT_SKIPPED: none).
	uint64_t last_skipped = ASYNC_PIPELINE_NOT_SKIPPED;
};

// A draw into the target may be skipped while its pipeline is created only once the target holds a
// real render from an earlier frame, drawn again within ASYNC_TARGET_STALE_FRAMES. A target the game
// draws once (a baked sky, a LUT, a probe) and then samples would otherwise lose a skipped draw for
// good; one updated rarely keeps at least its first render. All draws of the first frame wait: a
// bake may take several draws in one frame.
[[nodiscard]] constexpr bool AsyncTargetDrawnBefore(const AsyncTargetHistory& history, uint64_t frame) {
	return history.first_drawn < frame && frame - history.last_drawn <= ASYNC_TARGET_STALE_FRAMES;
}

// Notes a draw drawn into the target at `frame`.
constexpr void AsyncTargetNoteDrawn(AsyncTargetHistory& history, uint64_t frame) {
	if (history.first_drawn == ASYNC_PIPELINE_NOT_SKIPPED || frame - history.last_drawn > ASYNC_TARGET_STALE_FRAMES) {
		history.first_drawn = frame;
	}
	history.last_drawn = frame;
}

// KYTY_DRAW_LOOKUP_MEMO: targets noted as drawn (AsyncTargetNoteDrawn), by key, with the frame of the note.
struct AsyncTargetNotes {
	struct Slot {
		uint64_t key   = 0;
		uint64_t frame = ASYNC_PIPELINE_NOT_SKIPPED;
	};
	Slot slots[64];

	// True when `key` was noted at `frame` already: another note would change nothing. False: the caller notes it.
	[[nodiscard]] constexpr bool Repeats(uint64_t key, uint64_t frame) {
		auto& slot = slots[(key * 0x9e3779b97f4a7c15ull) >> 58u];
		if (slot.key == key && slot.frame == frame) {
			return true;
		}
		slot = {key, frame};
		return false;
	}
};

// KYTY_ASYNC_CLEAR_STALE: a draw into the target was skipped in this guest frame or the one before.
[[nodiscard]] constexpr bool AsyncTargetSkippedLately(const AsyncTargetHistory& history, uint64_t frame) {
	return history.last_skipped != ASYNC_PIPELINE_NOT_SKIPPED && frame - history.last_skipped <= 1;
}

// KYTY_ASYNC_CLEAR_STALE: a color target of a running 3D pass still holds the previous frame's picture: its depth was
// cleared in this guest frame, and nothing wrote the color since the frame began. A game that redraws every pixel
// does not clear its colors; where skipped draws leave a hole, the old picture (at a view switch, another view)
// would show in it. Arguments: orders of GPU image writes (Image::gpu_write_seq, 0: not recorded).
[[nodiscard]] constexpr bool AsyncColorIsStale(uint64_t color_write, uint64_t depth_clear, uint64_t frame_start) {
	return color_write != 0 && color_write <= frame_start && depth_clear > frame_start;
}

// KYTY_ASYNC_GEOMETRY_PASS: a draw into a new target may be skipped too when it belongs to a 3D pass that
// already runs: at least two color targets of 256 or more on both sides, a depth write behind a depth test that
// can fail, and the depth target and one color target drawn before (AsyncTargetDrawnBefore). The game then adds a
// target to a pass it redraws; waiting for each pipeline of that pass in one frame froze it for seconds. A pass
// with only new targets still waits: the game may draw it once and keep the picture.
inline constexpr uint32_t ASYNC_GEOMETRY_PASS_MIN_SIDE = 256;
[[nodiscard]] constexpr bool AsyncGeometryPassRuns(uint32_t colors, uint32_t colors_drawn_before, bool depth_drawn_before,
                                                   uint32_t smallest_side, bool depth_tested_and_written) {
	return depth_tested_and_written && colors >= 2 && smallest_side >= ASYNC_GEOMETRY_PASS_MIN_SIDE &&
	       depth_drawn_before && colors_drawn_before != 0;
}

// KYTY_PS_EMIT_ASYNC: what a draw does with the pixel permutation a worker is emitting for it.
//   Finish: emitted; the draw thread makes its module and draws.
//   Skip:   not emitted yet, the draw may be skipped (async rules) and its cap is not reached.
//   Wait:   not emitted yet and the draw cannot be skipped: it waits (or emits it itself).
enum class PsEmitPending { Finish, Skip, Wait };

// `first_skip`: as AsyncPipelineMaySkip (set at the first skip). `may_skip`: the draw passes the async
// skip rules now; a draw that does not (or one past the cap) never adds to the cap.
[[nodiscard]] constexpr PsEmitPending PsEmitDecide(bool emitted, bool may_skip, uint64_t& first_skip,
                                                   uint64_t frame) {
	if (emitted) return PsEmitPending::Finish;
	return may_skip && AsyncPipelineMaySkip(first_skip, frame) ? PsEmitPending::Skip : PsEmitPending::Wait;
}

// KYTY_PS_PREP_ASYNC: a new pretranslated pixel program takes the plan its worker extracted, unless the
// program keeps a linked source (its plan must carry that source's call-table reads).
[[nodiscard]] constexpr bool PsPrepTakesWorkerPlan(bool worker_plan, bool retained_source) {
	return worker_plan && !retained_source;
}

// KYTY_PS_PREP_ASYNC: whether a taken pixel program writes memory. With `prep` the program is still packed:
// the worker's flag answers and `program_writes` (which reads the program) is not called.
template <class ProgramWrites>
[[nodiscard]] constexpr bool PsPrepWrites(bool prep, bool worker_writes, ProgramWrites program_writes) {
	return prep ? worker_writes : program_writes();
}

// KYTY_PS_PREP_ASYNC: what the pretranslation pool does while its ready programs exceed the budget. Its worker
// plans go first (without its plan, the draw thread unpacks the program and extracts the plan, ~2 ms), then the
// oldest ready program (a whole translation on the draw thread). `plan_bytes`: what the plans count in `ready_bytes`.
enum class PretranslateOverBudget { None, DropPlan, Evict };
[[nodiscard]] constexpr PretranslateOverBudget PretranslateBudgetStep(uint64_t ready_bytes, uint64_t plan_bytes,
                                                                      uint64_t budget) {
	if (ready_bytes <= budget) {
		return PretranslateOverBudget::None;
	}
	return plan_bytes != 0 ? PretranslateOverBudget::DropPlan : PretranslateOverBudget::Evict;
}

// KYTY_PS_PREP_ASYNC: a worker extracts the plan of a key's first translation, unless the pool is full (at its
// last insertion the programs alone went over budget): the plan would be dropped at once, and the time delays
// the next translations. Nor while the plans not taken (held or dropped) pass a floor plus a share of the
// programs taken so far: a plan costs about twice a packed program, and some games take a few of thousands.
// Program takes, not plan takes, so the rule cannot latch off by its own skips.
inline constexpr uint64_t PsPrepUntakenPlanFloor    = 1024;
inline constexpr uint64_t PsPrepUntakenPlansPerTake = 10;
[[nodiscard]] constexpr bool PsPrepExtractPlan(bool first_translation, bool pool_full, uint64_t plans,
                                               uint64_t plans_taken, uint64_t programs_taken) {
	return first_translation && !pool_full &&
	       plans < plans_taken + PsPrepUntakenPlanFloor + PsPrepUntakenPlansPerTake * programs_taken;
}

// KYTY_ASYNC_SHOWN_FIRST: guest frames without a skipped draw after which a key counts as no longer shown (the view
// moved on): nothing on screen misses its pipeline, so the others go first.
inline constexpr uint64_t ASYNC_PIPELINE_SHOWN_FRAMES = 10;

// Turn of a skipped key among the skipped ones (lowest first; the first skip decides within a turn). `uncapped`
// (KYTY_ASYNC_TESS, tessellation): no cap to miss, so it goes after the capped keys still shown; ahead of them, its
// creations of seconds held every worker while capped keys reached their cap. `overdue`: its draw was still skipped
// ASYNC_PIPELINE_SKIP_FRAMES after the first skip; it then waits no longer than they do (it stayed missing for up to
// 47 s while hundreds of keys went ahead, many no longer shown). `last_skip`: guest frame of the last skipped draw
// (ASYNC_PIPELINE_NOT_SKIPPED: just handed out, shown).
[[nodiscard]] constexpr uint32_t AsyncPipelineTurn(bool uncapped, bool overdue, uint64_t last_skip, uint64_t frame) {
	const bool shown =
	    last_skip == ASYNC_PIPELINE_NOT_SKIPPED || frame <= last_skip + ASYNC_PIPELINE_SHOWN_FRAMES;
	if (shown) return uncapped && !overdue ? 1 : 0;
	return uncapped ? 3 : 2;
}

// The next job for a pipeline worker: the blocking keys first (predicted for a draw that may not be skipped: the
// draw thread stops at it, and creates it itself while it is still queued), then the skipped keys, by `turn(job)`
// (AsyncPipelineTurn, 0 first) and in first-skip order within a turn (the nearest cap first), then the other
// predicted ones. LIFO among skipped keys left the oldest queued until their cap, and the draw then created it
// inline. One of the queues is not empty.
template <class Queue, class Turn>
[[nodiscard]] constexpr typename Queue::value_type AsyncPipelinePop(Queue& blocking, Queue& skipped, Queue& predicted,
                                                                    Turn turn) {
	auto& from = !blocking.empty() ? blocking : !skipped.empty() ? skipped : predicted;
	auto  next = from.begin();
	if (&from == &skipped) {
		uint32_t first = turn(*next);
		for (auto it = std::next(next); first != 0 && it != skipped.end(); ++it) {
			if (const uint32_t value = turn(*it); value < first) {
				first = value;
				next  = it;
			}
		}
	}
	auto job = std::move(*next);
	from.erase(next);
	return job;
}

} // namespace Libs::Graphics

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_ASYNCPIPELINEPOLICY_H_ */
