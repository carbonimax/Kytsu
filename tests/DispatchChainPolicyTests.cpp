#include "graphics/host_gpu/renderer/dispatchChainPolicy.h"
#include "graphics/host_gpu/renderer/uploadHeadPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace Libs::Graphics::DispatchChain;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "DispatchChainPolicyTests: failed: %s\n", message);
		std::abort();
	}
}

Accesses Make(std::initializer_list<Access> ranges, bool writes, bool unknown = false) {
	Accesses result;
	result.ranges.assign(ranges.begin(), ranges.end());
	result.writes  = writes;
	result.unknown = unknown;
	return result;
}

constexpr uint64_t BufferA = 0x1000;
constexpr uint64_t BufferB = 0x2000;

// Decides, then commits, as DispatchDirect does.
Decision Record(State& state, const Accesses& next, uint64_t epoch) {
	const auto decision = Decide(state, next, epoch);
	Commit(state, next, epoch, decision.barrier);
	return decision;
}

} // namespace

int main() {
	const auto read_a  = Make({{BufferA, 0, 256, false}}, false);
	const auto write_a = Make({{BufferA, 0, 256, true}}, true);
	const auto write_a_hi = Make({{BufferA, 256, 512, true}}, true);
	const auto write_b = Make({{BufferB, 0, 64, true}}, true);
	const auto read_b  = Make({{BufferB, 0, 64, false}}, false);

	{
		// A chain opens with the hazard barrier of a writer, as without chaining.
		State state;
		const auto first = Record(state, write_a, 1);
		Check(first.barrier == Barrier::Hazard && first.reason == Reason::Fresh, "a writer opening a chain waits for earlier work");
		Check(state.pending && state.hazard_done, "the chain owes its trailing barrier");
		// Disjoint writers of the same epoch share the barriers.
		const auto second = Record(state, write_b, 1);
		Check(second.barrier == Barrier::None && second.reason == Reason::Chained, "disjoint writers of one epoch chain");
		const auto third = Record(state, write_a_hi, 1);
		Check(third.barrier == Barrier::None, "adjacent ranges of one buffer do not overlap");
		// RAW on a buffer written since the last barrier keeps an ordering barrier.
		const auto raw = Record(state, read_b, 1);
		Check(raw.barrier == Barrier::ComputeToCompute && raw.reason == Reason::Conflict, "read after write in one epoch waits");
		// After that barrier, the window restarts with the reader only.
		Check(state.window.size() == 1, "a barrier restarts the tracked window");
		const auto war = Record(state, write_b, 1);
		Check(war.barrier == Barrier::ComputeToCompute && war.reason == Reason::Conflict, "write after read waits");
		const auto waw = Record(state, write_b, 1);
		Check(waw.barrier == Barrier::ComputeToCompute && waw.reason == Reason::Conflict, "write after write waits");
	}
	{
		// Readers never conflict with readers.
		State state;
		Check(Record(state, read_a, 1).barrier == Barrier::None, "a reader opening a chain needs no barrier");
		Check(!state.hazard_done, "a reader records no hazard barrier");
		Check(Record(state, read_a, 1).barrier == Barrier::None, "readers of one range chain");
		// The first writer of a chain opened by readers still waits for the earlier work.
		const auto writer = Record(state, write_b, 1);
		Check(writer.barrier == Barrier::Hazard && writer.reason == Reason::Hazard, "the first writer of a chain records the hazard barrier");
		Check(state.hazard_done, "one hazard barrier per chain");
		Check(Record(state, Make({{BufferA, 512, 600, true}}, true), 1).barrier == Barrier::None,
		      "later disjoint writers skip the hazard barrier");
	}
	{
		// A guest sync point orders the next dispatch after the chain.
		State state;
		Record(state, write_a, 1);
		const auto next = Record(state, write_b, 2);
		Check(next.barrier == Barrier::ComputeToCompute && next.reason == Reason::Epoch, "a new sync epoch orders the dispatches");
	}
	{
		// Unknown accesses on either side keep an ordering barrier.
		State state;
		Record(state, write_a, 1);
		const auto unknown = Record(state, Make({}, true, true), 1);
		Check(unknown.barrier == Barrier::ComputeToCompute && unknown.reason == Reason::Unknown, "an address writer waits for the chain");
		const auto after = Record(state, write_b, 1);
		Check(after.barrier == Barrier::ComputeToCompute && after.reason == Reason::Unknown, "the dispatch after an address writer waits for it");
		Check(Record(state, Make({{BufferB, 128, 192, true}}, true), 1).barrier == Barrier::None,
		      "once ordered after it, the chain continues");
	}
	{
		// Images are tracked as a whole.
		State state;
		Record(state, Make({{ImageKey(7), 0, UINT64_MAX, true}}, true), 1);
		Check(Record(state, Make({{ImageKey(8), 0, UINT64_MAX, false}}, false), 1).barrier == Barrier::None,
		      "another image chains");
		Check(Record(state, Make({{ImageKey(7), 0, UINT64_MAX, false}}, false), 1).barrier == Barrier::ComputeToCompute,
		      "sampling an image written in the chain waits");
		Check(ImageKey(7) != 7 && ImageKey(7) != BufferA, "image keys never alias buffer handles");
	}
	{
		// An image and a buffer over the same guest memory: different host resources, same bytes.
		State state;
		Record(state, Make({{ImageKey(3), 0, UINT64_MAX, false}, {GuestMemory, 0x10000, 0x90000, false}}, false), 1);
		const auto alias = Record(state, Make({{BufferA, 0, 0x4000, true}, {GuestMemory, 0x50000, 0x54000, true}}, true), 1);
		Check(alias.barrier == Barrier::Hazard, "the first writer still records the hazard barrier");
		const auto again = Record(state, Make({{BufferB, 0, 0x4000, true}, {GuestMemory, 0x50000, 0x54000, true}}, true), 1);
		Check(again.barrier == Barrier::ComputeToCompute && again.reason == Reason::Conflict,
		      "a write to guest memory written in the chain through another resource waits");
		Check(Record(state, Make({{BufferA, 0x8000, 0x9000, true}, {GuestMemory, 0x58000, 0x59000, true}}, true), 1).barrier == Barrier::None,
		      "disjoint guest memory chains");
	}
	{
		// The tracked window is bounded.
		State state;
		Record(state, read_a, 1);
		uint64_t ordered = 0;
		for (uint64_t i = 0; i < MaxTrackedRanges + 8; i++) {
			const auto d = Record(state, Make({{BufferB + 1 + i, 0, 16, false}}, false), 1);
			ordered += d.barrier != Barrier::None;
			Check(d.barrier == Barrier::None || d.reason == Reason::Cap, "only the cap orders disjoint readers");
		}
		Check(ordered == 1 && state.window.size() <= MaxTrackedRanges, "the cap restarts the window once");
	}
	{
		// Once the trailing barrier is recorded (anything else recorded), the next writer waits
		// for everything again.
		State state;
		Record(state, write_a, 1);
		state.Reset();
		const auto fresh = Record(state, write_b, 1);
		Check(fresh.barrier == Barrier::Hazard && fresh.reason == Reason::Fresh, "a flushed chain starts again with a hazard barrier");
	}
	{
		// An image transitioned inside the open chain leaves its repeated write barrier to the chain;
		// one transitioned before the chain opened, outside a chained dispatch, or in a closed chain
		// keeps it.
		State state;
		const auto before_open = state.generation;
		Check(!ChainOrdersImageRewrite(state, true, before_open), "no open chain: the image barrier stays");
		Record(state, Make({{ImageKey(5), 0, UINT64_MAX, true}}, true), 1);
		Check(ChainOrdersImageRewrite(state, true, state.generation), "transitioned in this chain: the chain orders it");
		Check(!ChainOrdersImageRewrite(state, false, state.generation), "outside a chained dispatch: the image barrier stays");
		Check(!ChainOrdersImageRewrite(state, true, 0), "transitioned outside a chain: the image barrier stays");
		Check(ChainOrdersImageAccessChange(state, true, state.generation, true),
		      "an access change of a whole image transitioned in this chain: the chain orders it");
		Check(!ChainOrdersImageAccessChange(state, true, state.generation, false),
		      "per-subresource states may hold accesses from before the chain: the image barrier stays");
		Check(!ChainOrdersImageAccessChange(state, true, 0, true),
		      "an access change of an image transitioned outside a chain: the image barrier stays");
		const auto rewrite = Record(state, Make({{ImageKey(5), 0, UINT64_MAX, true}}, true), 1);
		Check(rewrite.barrier == Barrier::ComputeToCompute && rewrite.reason == Reason::Conflict,
		      "the chain orders the rewrite of an image written since its last barrier");
		const auto closed = state.generation;
		state.Reset();
		Check(state.generation != closed, "closing the chain changes its generation");
		Record(state, write_a, 1);
		Check(!ChainOrdersImageRewrite(state, true, closed), "transitioned in a closed chain: the image barrier stays");
		State other;
		Check(other.generation != state.generation, "chains of different command buffers never share a generation");
	}
	{
		// An image no dispatch of the chain transitioned: its accesses precede the chain, which the
		// chain's hazard barrier orders, recorded before this dispatch or by Decide for a writer.
		State state;
		Check(ChainOrdersOlderImageAccess(state, true, true, 0), "a writer opening a chain gets the hazard barrier");
		Check(!ChainOrdersOlderImageAccess(state, true, false, 0), "a reader opening a chain has no barrier");
		Check(!ChainOrdersOlderImageAccess(state, false, true, 0), "outside a chained dispatch: the image barrier stays");
		Record(state, Make({{BufferB, 0, 256, false}}, false), 1); // read-only chain: no hazard barrier yet
		Check(!ChainOrdersOlderImageAccess(state, true, false, 0), "a reader in a chain without hazard barrier");
		Check(ChainOrdersOlderImageAccess(state, true, true, 0), "a writer gets the chain's hazard barrier");
		Record(state, Make({{ImageKey(3), 0, UINT64_MAX, true}}, true), 1);
		Check(state.hazard_done, "a writer records the chain's hazard barrier");
		Check(ChainOrdersOlderImageAccess(state, true, false, 0), "a reader after the chain's hazard barrier");
		Check(!ChainOrdersOlderImageAccess(state, true, false, state.generation),
		      "an image transitioned in this chain is the chain's own ordering, not the hazard barrier's");
		SkippedImage older {ImageKey(8), state.generation, 0x55, false, true};
		Check(CheckSkippedImage(state, older, Make({}, false), 0x55, Barrier::None) == SkipFault::None,
		      "a skip left to the recorded hazard barrier passes");
		State reader;
		Record(reader, Make({{BufferB, 0, 256, false}}, false), 1);
		SkippedImage early {ImageKey(8), reader.generation, 0x55, false, true};
		Check(CheckSkippedImage(reader, early, Make({}, false), 0x55, Barrier::None) == SkipFault::Range,
		      "a skip with no hazard barrier in the chain must trigger");
		Check(CheckSkippedImage(reader, early, Make({}, true), 0x55, Barrier::Hazard) == SkipFault::None,
		      "a skip before the chain's hazard barrier passes");
		State fresh;
		SkippedImage first {ImageKey(8), fresh.generation, 0x55, false, true};
		Check(CheckSkippedImage(fresh, first, Make({}, true), 0x55, Barrier::Hazard) == SkipFault::None,
		      "a skip at the writer that opens the chain passes");
	}
	{
		// KYTY_SKIP_REPEATED_IMAGE_BARRIERS_VERIFY: a skip is fine only when the chain really orders
		// the image at the dispatch it was recorded for.
		constexpr uint64_t Cmd   = 0x77;
		const auto         image = ImageKey(9);
		const auto         uses  = Make({{image, 0, UINT64_MAX, true}}, true);
		const auto         other = Make({{BufferB, 0, 256, false}}, false);
		State state;
		Record(state, uses, 1); // the image's first transition, in a dispatch that lists it
		NoteChainImages(state, uses);
		const SkippedImage skip {image, state.generation, Cmd, true};
		Check(CheckSkippedImage(state, skip, uses, Cmd, Barrier::None) == SkipFault::None, "an ordered skip passes");
		Check(CheckSkippedImage(state, skip, other, Cmd, Barrier::None) == SkipFault::NotInDispatch,
		      "a skip whose dispatch does not list the image must trigger");
		Check(CheckSkippedImage(state, skip, other, Cmd, Barrier::ComputeToCompute) == SkipFault::None,
		      "a compute barrier before the dispatch orders the chain's earlier dispatches");
		Check(CheckSkippedImage(state, skip, uses, Cmd + 1, Barrier::None) == SkipFault::OtherBuffer,
		      "a skip recorded for another command buffer must trigger");
		SkippedImage uncovered = skip;
		uncovered.covered      = false;
		Check(CheckSkippedImage(state, uncovered, uses, Cmd, Barrier::None) == SkipFault::None,
		      "the chain's hazard barrier orders older work on other subresources");
		State reader;
		const auto reads = Make({{image, 0, UINT64_MAX, false}}, false);
		Record(reader, reads, 1); // a read-only first dispatch: no hazard barrier
		NoteChainImages(reader, reads);
		uncovered.generation = reader.generation;
		Check(CheckSkippedImage(reader, uncovered, reads, Cmd, Barrier::None) == SkipFault::Range,
		      "subresources the chain never transitioned, without a hazard barrier, must trigger");
		Check(CheckSkippedImage(reader, uncovered, reads, Cmd, Barrier::ComputeToCompute) == SkipFault::Range,
		      "a compute -> compute barrier does not order older non-dispatch work");
		Check(CheckSkippedImage(reader, uncovered, reads, Cmd, Barrier::Hazard) == SkipFault::None,
		      "a hazard barrier before the dispatch orders all earlier work");
		State unlisted;
		Record(unlisted, other, 1); // the first transition's dispatch did not list the image
		NoteChainImages(unlisted, other);
		const SkippedImage orphan {image, unlisted.generation, Cmd, true};
		Check(CheckSkippedImage(unlisted, orphan, uses, Cmd, Barrier::None) == SkipFault::NotInChain,
		      "an image no earlier dispatch of the chain listed must trigger");
		const auto closed = state.generation;
		state.Reset();
		Record(state, uses, 1);
		Check(state.verify_images.empty(), "closing the chain empties its image set");
		Check(CheckSkippedImage(state, SkippedImage {image, closed, Cmd, true}, uses, Cmd, Barrier::None) == SkipFault::Closed,
		      "a skip whose chain closed before the dispatch must trigger");
		Check(CheckSkippedImage(State {}, skip, uses, Cmd, Barrier::None) == SkipFault::Closed,
		      "a skip with no open chain must trigger");
	}
	{
		// KYTY_UPLOAD_HEAD: which uploads may run before the whole command buffer.
		using Libs::Graphics::UploadHead::TouchLog;
		using Libs::Graphics::UploadHead::Use;
		TouchLog log;
		Check(log.Find(0, UINT64_MAX) == Use::Free, "nothing recorded yet: any upload may move");
		log.StartOperation();
		log.Note(0x1000, 0x2000);
		Check(log.Find(0x0, 0x1000) == Use::Free && log.Find(0x2000, 0x3000) == Use::Free,
		      "ranges that only touch at an end do not overlap");
		Check(log.Find(0x1fff, 0x3000) == Use::Touched && log.Find(0x0, 0x1001) == Use::Touched &&
		          log.Find(0x0, 0x9000) == Use::Touched && log.Find(0x1800, 0x1801) == Use::Touched,
		      "one shared byte keeps the upload in place");
		log.Note(0x1000, 0x1800);
		Check(log.Size() == 1, "a range inside the last one of the same operation is not kept twice");
		// A submission inside the operation: its commands are recorded after it.
		log.Restart();
		Check(log.Find(0x1000, 0x2000) == Use::Touched, "the open operation keeps its ranges across a submission");
		log.StartOperation();
		log.Note(0x1000, 0x1800);
		Check(log.Size() == 2, "a repeat by a new operation is kept: the earlier entry may be forgotten");
		log.Restart();
		Check(log.Find(0x1000, 0x1800) == Use::Touched && log.Find(0x1800, 0x2000) == Use::Free,
		      "a new command buffer forgets the finished operations only");
		log.NoteAll();
		Check(log.Find(0x9000, 0x9001) == Use::Unknown, "after an address reader nothing moves");
		log.StartOperation();
		log.Note(0x5000, 0x6000);
		Check(log.Find(0x9000, 0x9001) == Use::Unknown, "the next operations do not move either");
		log.Restart();
		Check(log.Find(0x9000, 0x9001) == Use::Free && log.Find(0x5000, 0x5001) == Use::Touched,
		      "the next command buffer starts again, with the open operation's ranges");
		for (uint64_t i = 0; i <= TouchLog::MaxRanges; i++) {
			log.Note(0x10000 + i * 0x20, 0x10010 + i * 0x20);
		}
		Check(log.Find(0x9000, 0x9001) == Use::Unknown, "a full log moves nothing");
	}
	std::printf("DispatchChainPolicyTests: ok\n");
	return 0;
}
