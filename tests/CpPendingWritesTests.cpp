#include "graphics/host_gpu/renderer/cpPendingWrites.h"

#include <cstdio>
#include <cstdlib>

namespace {

using Libs::Graphics::CpPipeline::PendingWrites;

int g_failures = 0;

void Check(bool ok, const char* what) {
	if (!ok) {
		std::printf("FAIL: %s\n", what);
		g_failures++;
	}
}

// A read before, inside, straddling and after a queued writer's range; the newest record wins.
void Overlaps() {
	PendingWrites p;
	Check(!p.Overlap(0x1000, 0x2000, 0).found, "empty set never overlaps");
	p.Add(0x1000, 0x2000, 5);
	p.Add(0x8000, 0x9000, 7);
	Check(!p.Overlap(0x0800, 0x1000, 0).found, "read ending at the range start is clear");
	Check(!p.Overlap(0x2000, 0x2004, 0).found, "read starting at the range end is clear");
	Check(!p.Overlap(0x3000, 0x7000, 0).found, "read between two ranges is clear (inside the bounds)");
	auto hit = p.Overlap(0x1ffc, 0x2004, 0);
	Check(hit.found && hit.record == 5 && !hit.shadow, "read straddling the end hits record 5");
	hit = p.Overlap(0x0000, 0x10000, 0);
	Check(hit.found && hit.record == 7, "read covering both hits the newest record (7)");
	Check(!p.Overlap(0x1800, 0x1800, 0).found, "empty read never overlaps");
}

// Records the back has finished no longer count; Expire drops them and shrinks the bounds.
void Expiry() {
	PendingWrites p;
	p.Add(0x1000, 0x2000, 5);
	p.Add(0x1000, 0x2000, 6);
	auto hit = p.Overlap(0x1000, 0x1004, 6);
	Check(hit.found && hit.record == 6, "record 5 finished: record 6 still hits");
	Check(!p.Overlap(0x1000, 0x1004, 7).found, "both finished: no hit before Expire");
	p.Expire(6);
	Check(p.Size() == 1, "Expire(6) keeps record 6 only");
	p.Expire(7);
	Check(p.Empty(), "Expire(7) empties the set");
	p.Add(0x5000, 0x6000, 9);
	Check(!p.Overlap(0x1000, 0x2000, 0).found, "bounds follow the remaining ranges");
	p.Clear();
	Check(p.Empty() && !p.Overlap(0x5000, 0x6000, 0).found, "Clear empties the set");
}

// Verify mode: shadow ranges report as shadow, never as a real hazard; a real one wins.
void Shadow() {
	PendingWrites p;
	p.Add(0x1000, 0x2000, 3, true);
	auto hit = p.Overlap(0x1000, 0x1004, 0);
	Check(hit.found && hit.shadow, "shadow-only overlap is a shadow hit");
	p.Add(0x1800, 0x2800, 4);
	hit = p.Overlap(0x1800, 0x1804, 0);
	Check(hit.found && !hit.shadow, "a real range overlapping too makes it a real hit");
	p.ClearShadow();
	Check(p.Size() == 1, "ClearShadow keeps the real range");
	Check(!p.Overlap(0x1000, 0x1004, 0).found, "the shadow range is gone");
	Check(p.Overlap(0x2400, 0x2404, 0).found, "the real range still hits");
}

// Degenerate adds are ignored.
void EmptyRanges() {
	PendingWrites p;
	p.Add(0x1000, 0x1000, 1);
	p.Add(0x2000, 0x1000, 1);
	Check(p.Empty(), "empty and inverted ranges are not added");
}

} // namespace

int main() {
	Overlaps();
	Expiry();
	Shadow();
	EmptyRanges();
	if (g_failures != 0) {
		std::printf("%d failure(s)\n", g_failures);
		return EXIT_FAILURE;
	}
	std::printf("cp pending writes: all tests passed\n");
	return EXIT_SUCCESS;
}
