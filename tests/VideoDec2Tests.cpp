#include "common/abi.h"
#include "loader/symbolDatabase.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

namespace Libs::VideoDec2 {
void InitVideoDec2_1(Loader::SymbolDatabase*);
}

namespace {

// The decoder configuration and memory information as titles lay them out.
struct DecoderConfig {
	size_t      this_size     = sizeof(DecoderConfig);
	uint32_t    resource_type = 1;
	uint32_t    codec_type    = 0;
	uint32_t    profile       = 0;
	uint32_t    max_level     = 0;
	int32_t     max_frame_width;
	int32_t     max_frame_height;
	int32_t     max_dpb_frame_count      = -1;
	uint32_t    decode_input_queue_depth = 1;
	void*       compute_queue            = nullptr;
	uint64_t    cpu_affinity_mask        = 0;
	int32_t     cpu_thread_priority      = 0;
	uint8_t     flags_and_reserved[4]    = {};
	const void* extra_config_info        = nullptr;
};

struct DecoderMemory {
	size_t   this_size              = sizeof(DecoderMemory);
	size_t   cpu_memory_size        = 0;
	void*    cpu_memory             = nullptr;
	size_t   gpu_memory_size        = 0;
	void*    gpu_memory             = nullptr;
	size_t   cpu_gpu_memory_size    = 0;
	void*    cpu_gpu_memory         = nullptr;
	size_t   max_frame_buffer_size  = 0;
	uint32_t frame_buffer_alignment = 0;
	uint32_t reserved0              = 0;
};

struct ComputeMemory {
	size_t this_size           = sizeof(ComputeMemory);
	size_t cpu_gpu_memory_size = 0;
	void*  cpu_gpu_memory      = nullptr;
};

constexpr uint32_t AVC = 1;

template <typename Function>
Function Export(const char* nid) {
	Loader::SymbolDatabase symbols;
	Libs::VideoDec2::InitVideoDec2_1(&symbols);
	const auto* symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
	EXPECT_NE(symbol, nullptr);
	return reinterpret_cast<Function>(symbol->vaddr);
}

using Query        = int32_t(KYTY_SYSV_ABI*)(const DecoderConfig*, DecoderMemory*);
using QueryCompute = int32_t(KYTY_SYSV_ABI*)(ComputeMemory*);

// A title with 13 MiB for the compute queue memory, the CPU-GPU block and the frames of a 544x304
// video skips the video when they do not fit.
TEST(VideoDec2, SmallVideoFitsAFixedMemoryPool) {
	constexpr size_t FRAME_POOL = 13u * 1024u * 1024u;
	constexpr size_t GPU_POOL   = 9u * 1024u * 1024u;
	constexpr size_t MIN_FRAMES = 4;

	ComputeMemory compute;
	ASSERT_EQ(Export<QueryCompute>("RnDibcGCPKw")(&compute), 0);
	const DecoderConfig config {.codec_type = AVC, .profile = 100, .max_frame_width = 544, .max_frame_height = 304};
	DecoderMemory       memory;
	ASSERT_EQ(Export<Query>("qqMCwlULR+E")(&config, &memory), 0);

	EXPECT_LE(compute.cpu_gpu_memory_size + memory.cpu_gpu_memory_size + MIN_FRAMES * memory.max_frame_buffer_size,
	          FRAME_POOL);
	EXPECT_LE(memory.gpu_memory_size, GPU_POOL);
}

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
