#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DISPATCHCHAINPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DISPATCHCHAINPOLICY_H_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

// Barrier choice for direct dispatches recorded back to back (KYTY_DISPATCH_CHAIN).
//
// Without chaining, a dispatch that writes memory waits for all earlier work (hazard barrier,
// ALL_COMMANDS -> COMPUTE) and every dispatch makes its accesses visible to all later work
// (COMPUTE -> ALL_COMMANDS). A chain keeps that outer pair but drops what lies between dispatches
// that follow each other with nothing else recorded in between:
// - the trailing barrier is deferred and recorded once, before the next command that is not a
//   chained dispatch (CommandBuffer::Handle) or at the end of the command buffer;
// - a dispatch of the chain waits for the previous ones (COMPUTE -> COMPUTE) when a guest sync
//   point separates them (cache flushes, acquires, releases, waits: the guest orders them there),
//   when it touches a resource that an earlier dispatch since the last barrier writes, or writes
//   one that such a dispatch reads (RAW, WAR, WAW on the host buffer range or image, or on the
//   guest memory behind them, as an image and a buffer may cover the same bytes), or when
//   either side reaches memory the bindings do not describe (address loads and stores, GDS
//   ordering, the image heap);
// - a writing dispatch still waits for earlier non-dispatch work once per chain (hazard barrier);
//   the first one already orders everything recorded before it ahead of all later dispatches.
namespace Libs::Graphics::DispatchChain {

// One resource range a dispatch reads or writes. Buffers: host buffer handle and byte range.
// Images: image identity (with ImageKey) over the whole image. Guest memory behind either:
// GuestMemory and the guest address range.
struct Access {
	uint64_t resource = 0;
	uint64_t begin    = 0;
	uint64_t end      = 0; // exclusive
	bool     write    = false;
};

inline constexpr uint64_t GuestMemory = 0;

[[nodiscard]] constexpr uint64_t ImageKey(uint32_t image_index) noexcept {
	return (uint64_t {1} << 63u) | image_index;
}

struct Accesses {
	std::vector<Access> ranges;
	bool                writes  = false; // the dispatch writes memory (it needs the hazard barrier)
	bool                unknown = false; // it reaches memory outside the described ranges
	void                Clear() {
		               ranges.clear();
		               writes  = false;
		               unknown = false;
	}
};

enum class Barrier : uint8_t {
	None,             // chained: no barrier before the dispatch
	ComputeToCompute, // ordered after the dispatches of the chain
	Hazard,           // ordered after all earlier work (as without chaining)
};

enum class Reason : uint8_t {
	Chained,  // same sync epoch, no overlap: no barrier
	Fresh,    // no chain open (something else was recorded since the last dispatch)
	Epoch,    // a guest sync point separates it from the chain
	Conflict, // RAW, WAR or WAW with a dispatch since the last barrier
	Unknown,  // address accesses, GDS or image heap on either side
	Cap,      // too many tracked ranges since the last barrier
	Hazard,   // a writer whose chain has no hazard barrier yet
};

// Chain identity: a new value at every chain close, unique across command buffers.
inline std::atomic<uint64_t> g_generations {0};
[[nodiscard]] inline uint64_t NextGeneration() noexcept {
	return g_generations.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Ranges tracked since the last barrier; above this, the next dispatch waits.
inline constexpr size_t MaxTrackedRanges = 512;

struct State {
	bool                pending     = false; // deferred trailing barrier owed
	bool                hazard_done = false; // the chain's hazard barrier is recorded
	bool                unknown     = false; // a dispatch since the last barrier is unknown
	uint64_t            epoch       = 0;
	uint64_t            generation  = NextGeneration(); // changes when the chain closes
	std::vector<Access> window; // accesses of the dispatches since the last barrier
	// KYTY_DISPATCH_CHAIN=2: guest address ranges of the same dispatches (verification only).
	std::vector<Access> guest_window;
	// KYTY_SKIP_REPEATED_IMAGE_BARRIERS_VERIFY: image keys of every dispatch since the chain opened.
	std::vector<uint64_t> verify_images;
	void                Reset() {
		               pending     = false;
		               hazard_done = false;
		               unknown     = false;
		               epoch       = 0;
		               generation  = NextGeneration();
		               window.clear();
		               guest_window.clear();
		               verify_images.clear();
	}
};

[[nodiscard]] inline bool Overlaps(const Access& a, const Access& b) noexcept {
	return a.resource == b.resource && a.begin < b.end && b.begin < a.end && (a.write || b.write);
}

[[nodiscard]] inline bool Conflicts(const std::vector<Access>& window, const Accesses& next) noexcept {
	for (const auto& a: next.ranges) {
		for (const auto& b: window) {
			if (Overlaps(a, b)) {
				return true;
			}
		}
	}
	return false;
}

struct Decision {
	Barrier barrier = Barrier::None;
	Reason  reason  = Reason::Chained;
};

// The barrier a dispatch needs before it, given the chain state and the current guest sync epoch.
[[nodiscard]] inline Decision Decide(const State& state, const Accesses& next, uint64_t epoch) noexcept {
	if (!state.pending) {
		return next.writes ? Decision {Barrier::Hazard, Reason::Fresh} : Decision {Barrier::None, Reason::Fresh};
	}
	if (next.writes && !state.hazard_done) {
		return {Barrier::Hazard, Reason::Hazard};
	}
	if (state.epoch != epoch) {
		return {Barrier::ComputeToCompute, Reason::Epoch};
	}
	if (state.unknown || next.unknown) {
		return {Barrier::ComputeToCompute, Reason::Unknown};
	}
	if (state.window.size() + next.ranges.size() > MaxTrackedRanges) {
		return {Barrier::ComputeToCompute, Reason::Cap};
	}
	if (Conflicts(state.window, next)) {
		return {Barrier::ComputeToCompute, Reason::Conflict};
	}
	return {Barrier::None, Reason::Chained};
}

// A dispatch of an open chain binds an image whose previous transition was also recorded inside
// this chain (image_generation == state.generation). Since then only chained dispatches were
// recorded, and the chain orders those by their image and guest memory accesses (Decide), so an
// image barrier that only repeats a write hazard (same layout, same access) adds nothing.
[[nodiscard]] inline bool ChainOrdersImageRewrite(const State& state, bool recording,
                                                  uint64_t image_generation) noexcept {
	return recording && state.pending && image_generation == state.generation;
}

// KYTY_STORAGE_IMAGES_STAY_GENERAL: a General -> General image barrier that only changes the shader
// read/write access orders memory alone. When the whole image is tracked as one state, its last
// transition (the one image_generation names) covered every subresource, so every earlier access
// of the image since then is a dispatch of this chain, which the chain orders against the next
// one by their image accesses (Decide). Per-subresource states may hold older accesses: kept.
[[nodiscard]] inline bool ChainOrdersImageAccessChange(const State& state, bool recording,
                                                      uint64_t image_generation, bool whole_image) noexcept {
	return whole_image && ChainOrdersImageRewrite(state, recording, image_generation);
}

// KYTY_STORAGE_IMAGES_STAY_GENERAL: a chained dispatch binds an image that no dispatch of this chain
// transitioned (image_generation is not the chain's), so every earlier access of the image was
// recorded before the chain opened (any other command closes it). The chain's hazard barrier
// (ALL_COMMANDS -> COMPUTE over all memory) orders that work before this dispatch: it is already
// recorded, or Decide records it right before a writing dispatch of a chain that has none. An image
// barrier that keeps the layout then adds nothing.
[[nodiscard]] inline bool ChainOrdersOlderImageAccess(const State& state, bool recording, bool writes,
                                                     uint64_t image_generation) noexcept {
	return recording && image_generation != state.generation &&
	       (writes || (state.pending && state.hazard_done));
}

// KYTY_SKIP_REPEATED_IMAGE_BARRIERS_VERIFY: an image barrier left to the chain, as recorded at the skip.
struct SkippedImage {
	uint64_t key        = 0;     // ImageKey of the image in the dispatch's bindings (0: not bound there)
	uint64_t generation = 0;     // chain generation at the skip
	uint64_t buffer     = 0;     // command buffer the skip was recorded for
	bool     covered    = false; // a transition earlier in this chain covered the skipped subresources
	bool     older      = false; // ChainOrdersOlderImageAccess: left to the chain's hazard barrier
};

enum class SkipFault : uint8_t {
	None,
	Closed,        // the chain closed (or was never open) between the skip and the dispatch's barrier
	OtherBuffer,   // skipped while recording another command buffer than the dispatch
	NotInDispatch, // the dispatch's accesses do not list the image: nothing orders it against the chain
	NotInChain,    // no earlier dispatch of the chain listed it: its earlier access is not ordered
	Range,         // subresources not transitioned in the chain, and no barrier of the chain orders older work
	Count
};

// The check of one skip at the dispatch it was recorded for, with the chain state before that
// dispatch commits (as Decide saw it) and the barrier Decide chose.
[[nodiscard]] inline SkipFault CheckSkippedImage(const State& state, const SkippedImage& skip,
                                                 const Accesses& next, uint64_t buffer,
                                                 Barrier barrier) noexcept {
	if (skip.older) {
		// The first dispatch of a chain is checked before the chain opens (state not pending yet).
		if (state.generation != skip.generation) {
			return SkipFault::Closed;
		}
		if (buffer != skip.buffer) {
			return SkipFault::OtherBuffer;
		}
		return barrier == Barrier::Hazard || state.hazard_done ? SkipFault::None : SkipFault::Range;
	}
	if (!state.pending || state.generation != skip.generation) {
		return SkipFault::Closed;
	}
	if (buffer != skip.buffer) {
		return SkipFault::OtherBuffer;
	}
	if (barrier == Barrier::Hazard) {
		return SkipFault::None; // waits for all earlier work
	}
	if (!skip.covered && !state.hazard_done) {
		return SkipFault::Range; // a compute -> compute barrier does not order older non-dispatch work
	}
	if (barrier == Barrier::ComputeToCompute) {
		return SkipFault::None; // waits for every earlier dispatch of the chain
	}
	const auto listed = [&](const std::vector<Access>& ranges) {
		for (const auto& range: ranges) {
			if (skip.key != 0 && range.resource == skip.key) {
				return true;
			}
		}
		return false;
	};
	if (!next.unknown && !listed(next.ranges)) {
		return SkipFault::NotInDispatch;
	}
	for (const auto key: state.verify_images) {
		if (skip.key != 0 && key == skip.key) {
			return SkipFault::None;
		}
	}
	return SkipFault::NotInChain;
}

// After Commit (verification only): the image keys of the dispatch join the chain's set.
inline void NoteChainImages(State& state, const Accesses& next) {
	for (const auto& range: next.ranges) {
		if ((range.resource >> 63u) != 0 &&
		    std::find(state.verify_images.begin(), state.verify_images.end(), range.resource) ==
		        state.verify_images.end()) {
			state.verify_images.push_back(range.resource);
		}
	}
}

// State after recording the dispatch with the barrier Decide chose.
inline void Commit(State& state, const Accesses& next, uint64_t epoch, Barrier barrier) {
	if (!state.pending || barrier != Barrier::None) {
		// Every barrier orders all earlier commands: the window restarts with this dispatch.
		state.window.clear();
		state.unknown = false;
	}
	if (!state.pending) {
		state.hazard_done = false;
	}
	state.pending = true;
	state.hazard_done |= barrier == Barrier::Hazard;
	state.unknown |= next.unknown;
	state.epoch = epoch;
	state.window.insert(state.window.end(), next.ranges.begin(), next.ranges.end());
}

} // namespace Libs::Graphics::DispatchChain

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DISPATCHCHAINPOLICY_H_
