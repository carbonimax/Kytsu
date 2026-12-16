#ifndef EMULATOR_SRC_GRAPHICS_SHADER_TESSPRETRANSLATEPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_SHADER_TESSPRETRANSLATEPOLICY_H_

#include <cstdint>

namespace Libs::Graphics {

// KYTY_TESS_PRETRANSLATE (ShaderPretranslate::TakeTess): what a LS, HS or DS program miss does.
//   Ready:   take the worker's translation; the draw thread only emits it.
//   Pending: a worker has the key queued or running; the draw is skipped.
//   Queue:   queue the key for a worker; the draw is skipped.
//   Inline:  translate on the draw thread, as without the option.
//   Wait:    the key was queued TESS_PRETRANSLATE_SKIP_FRAMES guest frames ago and is not ready: the draw
//            waits for its worker, or translates it itself if no worker started it.
enum class TessPretranslateTake { Ready, Pending, Queue, Inline, Wait };

// Guest frames a draw may be skipped while its stages are translated: the async pipeline cap.
inline constexpr uint64_t TESS_PRETRANSLATE_SKIP_FRAMES = 30;

// `held`: the pool holds a job of this key; `ready`: it is translated; `same_code`: its code words
// are the draw's; `seen`: the key was queued before (taken, failed, evicted or its worker retired);
// `stopped`: pretranslation stopped; `capped`: the held job was queued TESS_PRETRANSLATE_SKIP_FRAMES
// frames ago or more. A key is queued once: never again after a failure or eviction, and a pending
// one stops skipping at the cap, so a draw is never skipped for good. `may_skip` false (KYTY_VS_PRETRANSLATE: a
// draw the skip rules keep): never Pending or Queue; a held job is waited for rather than translated twice.
[[nodiscard]] constexpr TessPretranslateTake TessPretranslateDecide(bool held, bool ready, bool same_code,
                                                                    bool seen, bool stopped,
                                                                    bool capped = false, bool may_skip = true) {
	if (held) {
		return !ready      ? (capped || !may_skip ? TessPretranslateTake::Wait : TessPretranslateTake::Pending)
		       : same_code ? TessPretranslateTake::Ready
		                   : TessPretranslateTake::Inline;
	}
	return seen || stopped || !may_skip ? TessPretranslateTake::Inline : TessPretranslateTake::Queue;
}

// KYTY_VS_PRETRANSLATE: whether a vertex code may write memory, for the skip rules. A known code (compiled or
// loaded): its programs answer. A new one: when the draw may leave it to a worker (`scan_allowed`), the scan of
// its decoded instructions answers (Decoder::ProgramMayWriteMemory: any store, atomic, LDS or GDS write, call
// or unknown instruction); otherwise it may write. A code that may write is never skipped.
template <class ScanWrites>
[[nodiscard]] constexpr bool VertexCodeMayWrite(bool known, bool known_writes, bool scan_allowed,
                                                ScanWrites scan_writes) {
	return known ? known_writes : !scan_allowed || scan_writes();
}

// A later stage of a draw already skipped for a deferred stage: its push data cursor is wrong (the
// deferred stage did not advance it), so it is only queued if new; a ready translation stays for
// the next draw and nothing is translated inline. Queue: queue it; Pending: leave the pool as is.
[[nodiscard]] constexpr TessPretranslateTake TessPretranslatePeek(TessPretranslateTake take) {
	return take == TessPretranslateTake::Queue ? TessPretranslateTake::Queue : TessPretranslateTake::Pending;
}

} // namespace Libs::Graphics

#endif /* EMULATOR_SRC_GRAPHICS_SHADER_TESSPRETRANSLATEPOLICY_H_ */
