#include "graphics/host_gpu/renderer/cpEngagePolicy.h"
#include "graphics/host_gpu/renderer/meshIndirectPolicy.h"

#include <cstdio>
#include <cstdlib>

namespace {

using Libs::Graphics::MeshIndirect::GpuDue;
using Libs::Graphics::MeshIndirect::Mode;
using Libs::Graphics::MeshIndirect::ParseMode;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "MeshIndirectPolicyTests: failed: %s\n", message);
		std::abort();
	}
}

} // namespace

int main() {
	Check(ParseMode(nullptr) == Mode::Auto, "unset was not automatic");
	Check(ParseMode("1") == Mode::Always, "1 did not always read the records on the GPU");
	Check(ParseMode("0") == Mode::Never, "0 read the records on the GPU");
	Check(ParseMode("") == Mode::Never, "an empty value read the records on the GPU");

	Check(!GpuDue(Mode::Auto, 16'667, 25'000),
	      "automatic read the records on the GPU at the display rate");
	Check(GpuDue(Mode::Auto, 33'333, 25'000), "automatic left a slow game's records to the CPU");
	Check(GpuDue(Mode::Auto, 25'000, 25'000), "the threshold itself is not slow");
	using Libs::Graphics::CpPipeline::SlowFrameUs;
	Check(!GpuDue(Mode::Auto, 18'000, SlowFrameUs), "the default read a 60 Hz game's records on the GPU");
	Check(GpuDue(Mode::Auto, 21'000, SlowFrameUs), "the default left the records of a scene dipping under 25 ms to the CPU");
	Check(!GpuDue(Mode::Auto, 0, 25'000),
	      "automatic read the records on the GPU before the first frame");
	Check(GpuDue(Mode::Auto, 0, 0), "a zero threshold did not always read the records on the GPU");
	Check(GpuDue(Mode::Always, 0, 25'000), "always did not read the records on the GPU");
	Check(!GpuDue(Mode::Never, 100'000, 0), "never read the records on the GPU");

	std::puts("MeshIndirectPolicyTests: all cases passed");
	return 0;
}
