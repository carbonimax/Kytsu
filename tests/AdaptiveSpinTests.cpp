#include "graphics/host_gpu/renderer/adaptiveSpin.h"

#include <cstdio>
#include <cstdlib>

using Libs::Graphics::AdaptiveSpin;

int main() {
	const auto check = [](bool ok, const char* what) {
		if (!ok) {
			std::printf("FAILED: %s\n", what);
			std::exit(1);
		}
	};

	AdaptiveSpin spin;
	int          polls = 0;
	check(spin.Until([&] { return ++polls == 3; }), "a condition met while polling ends the wait");
	check(polls == 3, "polling stops as soon as the condition is met");

	// Long waits: the budget falls until only one wait in eight polls at all.
	const auto polled = [&] {
		bool called = false;
		check(!spin.Until([&] { called = true; return false; }), "an unmet condition is not reported met");
		return called;
	};
	for (int i = 0; i < 4; i++) {
		check(polled(), "the first long waits still poll");
	}
	int probes = 0;
	for (uint32_t i = 0; i < 8 * AdaptiveSpin::kProbeEvery; i++) {
		probes += polled() ? 1 : 0;
	}
	check(probes == 8, "after long waits one wait in eight polls");

	// A probe that succeeds brings the active wait back.
	while (!spin.Until([] { return true; })) {
	}
	check(polled(), "a successful probe restores the active wait");
	std::printf("adaptive spin: ok\n");
	return 0;
}
