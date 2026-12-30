#include "graphics/host_gpu/renderer/mipStatsPolicy.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

using namespace std::chrono_literals;
using Libs::Graphics::MipStats::Policy;
using Libs::Graphics::MipStats::Samples;

namespace {

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAILED: %s\n", what);
		std::exit(1);
	}
}

constexpr uint64_t HeadSize = 0x20000;
constexpr uint32_t HeadLod  = 0x400; // MIN_LOD 4.0

constexpr uint64_t Value(uint64_t finest, uint64_t free, uint64_t id, uint64_t clamped) {
	return finest << 56u | free << 32u | id << 24u | clamped;
}

bool AsksForMore(uint64_t value) {
	return (value & 0xffffffu) != 0;
}

struct Reporter {
	Policy                    policy;
	Samples                   samples;
	Policy::Time              t {};
	std::array<uint64_t, 256> values {};

	void Report(bool reset = true) { policy.Report(samples, reset, t, values); }

	// Whether the reduced texture at `address`, drawn now, asks for its details.
	bool Asks(uint64_t address) {
		samples.Mark(7, address, 0, HeadLod);
		Report();
		return AsksForMore(values[7]);
	}

	// The seconds during which it asked, seen twice per second as in the game that looped.
	int SecondsAsked(uint64_t address, int seconds) {
		int asked = 0;
		for (int i = 0; i < seconds * 2; i++, t += 500ms) {
			asked += Asks(address) ? 1 : 0;
		}
		return asked / 2;
	}
};

void Counters() {
	Reporter r;
	r.samples.Mark(1, 0x1000, 0, 0);
	r.samples.Mark(2, 0x2000, 1, 0);
	r.samples.Mark(3, 0x3000, 0, HeadLod);
	r.samples.Mark(4, 0x4000, 0, HeadLod);
	r.samples.Mark(4, 0x5000, 0, 0);
	r.samples.MarkHeap(5);
	for (const bool reset: {false, true}) {
		r.Report(reset);
		Check(r.values[0] == Value(15, 0, 0, 0), "a counter no draw used reports no sample");
		Check(r.values[1] == Value(0, 1, 1, 0), "a whole texture reports mip 0");
		Check(r.values[2] == Value(1, 1, 2, 0), "a texture reports its base level");
		Check(r.values[3] == Value(0, 0, 3, 1), "a reduced texture asks for mip 0");
		Check(r.values[4] == Value(0, 1, 4, 1), "the textures of one counter add up");
		Check(r.values[5] == 0, "a counter of the image heap always reports mip 0");
	}
	r.Report();
	Check(r.values[1] == Value(15, 0, 1, 0) && r.values[3] == Value(15, 0, 3, 0),
	      "a reset starts the counting anew");
	Check(r.values[5] == 0, "the image heap is not forgotten");

	for (uint64_t i = 0; i < 5000; i++) {
		r.samples.Mark(static_cast<uint32_t>(i), (i + 1) << 20u, 0, HeadLod);
	}
	r.Report();
	for (uint64_t i = 0; i < 256; i++) {
		Check(i == 5 || (r.values[i] >> 56u) <= 4u,
		      "no counter is lost when too many reduced textures are drawn");
	}
}

void Hold() {
	Reporter r;
	r.policy.NoteFileRead(1, 0x100000, HeadSize, r.t);
	r.policy.NoteFileRead(2, 0x120000, HeadSize, r.t);
	Check(r.Asks(0x100100) && r.Asks(0x120100), "a texture never loaded in full asks for it");
	r.t += 500ms;
	r.policy.NoteFileRead(1, 0x1000000, 0x800000, r.t);
	r.samples.Mark(7, 0x1000000, 0, 0x100);
	r.Report();
	Check(r.values[7] == Value(0, 1, 7, 0),
	      "a texture loaded without its first mip is whole and does not ask");
	r.t += 100ms;
	r.policy.NoteFileRead(1, 0x140000, HeadSize, r.t); // dropped
	Check(!r.Asks(0x140100) && r.values[7] == Value(4, 1, 7, 0),
	      "a texture dropped right after its load does not ask again at once");
	Check(r.Asks(0x120100), "the other textures still ask");
	Check(r.SecondsAsked(0x140100, 14) == 0, "it rests");
	r.t += 1s;
	Check(r.Asks(0x140100), "the texture asks again later");

	r.policy.NoteFileRead(1, 0x1000000, 0x200000, r.t); // loaded with fewer mips than before
	r.t += 1s;
	Check(!r.Asks(0x140100), "a second drop holds the texture again, whatever the size loaded");
	Check(r.SecondsAsked(0x140100, 28) == 0, "for longer");
	r.t += 1s;
	Check(r.Asks(0x140100), "the longer hold ends");

	r.policy.NoteFileRead(1, 0x1000000, 0x200000, r.t);
	r.t += 1s;
	Check(!r.Asks(0x140100), "a third drop holds the texture");
	r.t += Policy::OutOfView + 1s;
	Check(r.Asks(0x140100) && r.SecondsAsked(0x140100, 1) == 1,
	      "a held texture that comes back in view asks at once");

	r.policy.NoteFileRead(1, 0x1000000, 0x200000, r.t);
	r.t += 1s;
	Check(!r.Asks(0x140100), "it is held again if the game drops it");
	r.policy.NoteFileRead(3, 0x140000, HeadSize, r.t);
	r.t += Policy::Patience + Policy::HoldMax;
	Check(r.Asks(0x140100), "memory read from another file forgets the previous texture");
}

// How long a texture was whole does not matter, only whether it was still drawn when dropped.
void InView() {
	constexpr uint64_t Head = 0x100000, Whole = 0x1000000;
	for (const uint32_t whole_lod: {0u, 0x100u}) {
		Reporter r;
		r.policy.NoteFileRead(1, Head, HeadSize, r.t);
		Check(r.Asks(Head), "a reduced texture asks");
		r.policy.NoteFileRead(1, Whole, 0x200000, r.t);
		for (int i = 0; i < 8; i++, r.t += 500ms) {
			r.samples.Mark(7, Whole, 0, whole_lod);
			r.Report();
			Check(r.values[7] == Value(0, 1, 7, 0), "a whole texture does not ask");
		}
		r.policy.NoteFileRead(1, Head, HeadSize, r.t);
		Check(!r.Asks(Head), "a texture dropped while in view is held");
		r.t += Policy::HoldFirst - 4s;
		r.policy.NoteFileRead(1, Whole, 0x200000, r.t);
		r.samples.Mark(7, Whole, 0, whole_lod);
		r.Report();
		r.t += Policy::OutOfView + 1s;
		r.policy.NoteFileRead(1, Head, HeadSize, r.t);
		Check(r.Asks(Head), "a texture dropped out of view asks at once when it comes back");
	}
}

// The game soon gives the memory of a reduced texture to another one.
void MemoryUsedAgain() {
	constexpr uint64_t Head = 0x100000, Whole = 0x1000000;
	{
		Reporter r;
		r.policy.NoteFileRead(2, Head, HeadSize, r.t);
		Check(r.Asks(Head), "a reduced texture asks");
		r.policy.NoteFileRead(1, 0x200000, HeadSize, r.t);
		r.t += Policy::OutOfView + 1s;
		Check(r.Asks(0x200000), "another one asks");
		r.policy.NoteFileRead(1, Whole, 0x200000, r.t);
		r.t += 100ms;
		r.policy.NoteFileRead(1, Head, HeadSize, r.t); // dropped before any report saw it whole
		Check(!r.Asks(Head), "memory last drawn for another texture does not cancel a pause");
		Check(r.SecondsAsked(Head, 14) == 0, "the pause goes on");
	}
	{
		Reporter r;
		r.policy.NoteFileRead(2, Head, HeadSize, r.t);
		Check(r.SecondsAsked(Head, 4) == 2 && !r.Asks(Head), "a texture that asked in vain rests");
		r.policy.NoteFileRead(1, Head, HeadSize, r.t);
		Check(r.Asks(Head), "a texture does not inherit the pause of the one before it");
		Check(r.SecondsAsked(Head, 2) == 2, "it asks for as long as any other");
		r.policy.NoteFileRead(2, 0x200000, HeadSize, r.t);
		Check(!r.Asks(0x200000), "a pause follows its texture to other memory");
	}
}

void Patience() {
	Reporter r;
	Check(r.SecondsAsked(0x1000, 2) == 2, "a reduced texture asks for its details");
	Check(r.SecondsAsked(0x1000, 15) == 0, "a texture that asked in vain rests");
	Check(r.SecondsAsked(0x1000, 2) == 2, "it asks again after the rest");
	Check(r.SecondsAsked(0x1000, 30) == 0, "the next rest is twice as long");
	r.t += Policy::OutOfView + 1s;
	Check(r.SecondsAsked(0x1000, 2) == 2, "a texture back in view asks at once");
}

struct Loads {
	uint32_t total      = 0; // in the last 5 of 10 minutes
	uint32_t of_texture = 0; // of the texture loaded most often
	uint32_t reduced    = 0; // textures reduced at the end
};

// A streamer with the rules of the game that looped: it loads a reduced texture that asks or
// reports mip 0, and above 90 % of its memory drops every whole texture whose mip record is above
// 0. A counter is reported once per 16 frames, and its last report applies to the record at each
// frame. A record starts at 2 with each load or drop, then takes the last report at once if
// `inherits`, else waits for a new one: the game does both. The textures of a group (a material)
// are loaded and dropped by the record of the last one here. `whole_lod`: the MIN_LOD of a whole
// texture, 1.0 for those the game loads without their first mip.
Loads LoadsInFiveMinutes(bool old_report, uint32_t group, bool inherits, uint32_t whole_lod) {
	struct Texture {
		uint64_t address = 0;
		float    mip     = 2.0f;
		bool     full    = false;
		bool     asks    = false;
		bool     waits   = false;
	};
	constexpr uint64_t    Pool = 4608, Size = 110; // MiB: 40 textures in view take 95 %
	Reporter              r;
	std::vector<Texture>  textures(40);
	std::deque<uint64_t>  heads; // free memory for reduced textures, the oldest used first
	std::vector<uint32_t> loads(textures.size());
	uint64_t              next = 1, used = 0;
	const auto            place = [&](uint32_t i, bool full) {
		uint64_t address = next++ << 32u;
		if (!full && !heads.empty()) {
			address = heads.front();
			heads.pop_front();
		} else if (full) {
			heads.push_back(textures[i].address);
		}
		textures[i] = {address, 2.0f, full, false, !inherits};
		r.policy.NoteFileRead(i, address, full ? Size << 20u : HeadSize, r.t);
	};
	for (uint32_t i = 0; i < textures.size(); i++) {
		place(i, false);
	}
	constexpr uint32_t Frames = 10 * 60 * 32;
	for (uint32_t frame = 0; frame < Frames; frame++, r.t += 31ms) {
		if (frame % 16 == 0) {
			for (uint32_t i = 0; i < textures.size(); i++) {
				textures[i].waits = false;
				r.samples.Mark(i, textures[i].address, 0, textures[i].full ? whole_lod : HeadLod);
			}
			r.Report();
		}
		for (uint32_t i = 0; i < textures.size(); i++) {
			auto& texture = textures[i];
			if (!texture.waits) {
				const uint64_t value = old_report ? 0 : r.values[i];
				texture.mip  = std::min(texture.mip + 0.05f, static_cast<float>(value >> 56u));
				texture.asks = AsksForMore(value);
			}
		}
		const bool drop = used * 10 > Pool * 9;
		for (uint32_t i = 0; i < textures.size(); i++) {
			const auto& texture = textures[i];
			const auto& judged  = textures[i / group * group + group - 1];
			if (drop && texture.full && judged.mip > 0.0f) {
				place(i, false);
				used -= Size;
			} else if (!drop && !texture.full && (judged.asks || judged.mip == 0.0f)) {
				place(i, true);
				used += Size;
				loads[i] += frame >= Frames / 2 ? 1u : 0u;
				break;
			}
		}
	}
	Loads sum;
	for (const auto& texture: textures) {
		sum.reduced += texture.full ? 0u : 1u;
	}
	for (const auto n: loads) {
		sum.total += n;
		sum.of_texture = std::max(sum.of_texture, n);
	}
	return sum;
}

} // namespace

int main() {
	Counters();
	Hold();
	InView();
	MemoryUsedAgain();
	Patience();
	for (const uint32_t group: {1u, 2u, 4u}) {
		for (const bool inherits: {false, true}) {
			for (const uint32_t whole_lod: {0u, 0x100u}) {
				const auto before = LoadsInFiveMinutes(true, group, inherits, whole_lod);
				const auto after  = LoadsInFiveMinutes(false, group, inherits, whole_lod);
				std::printf("loads in 5 minutes of a still scene, groups of %u%s%s: %u with zero "
				            "reports, %u now (%u of one texture), %u of 40 textures reduced at the "
				            "end\n",
				            group, inherits ? ", new records inherit" : "",
				            whole_lod != 0 ? ", loaded without mip 0" : "", before.total,
				            after.total, after.of_texture, after.reduced);
				// Zero reports do not loop in the other cases.
				Check(group > 2 || inherits || before.total > 1000,
				      "the model streamer loops on zero reports");
				Check(after.total <= 50, "a still scene stops loading textures");
				Check(after.reduced <= 5, "the textures that fit in memory stay whole");
			}
		}
	}
	std::printf("mip stats policy: ok\n");
}
