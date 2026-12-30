#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCESNAPSHOT_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCESNAPSHOT_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {

struct DescriptorValue {
	std::array<uint32_t, 8> dwords      = {};
	uint32_t                dword_count = 0;

	bool operator==(const DescriptorValue& other) const {
		return dword_count == other.dword_count && dwords == other.dwords;
	}
};

enum class UniformFillKind { None, Buffer, Image };

struct UniformFill {
	UniformFillKind          kind         = UniformFillKind::None;
	uint32_t                 resource     = 0;
	std::array<uint32_t, 3> group_stride {};
	uint32_t                 words        = 0;
	uint32_t                 value        = 0;
	uint32_t                 bounded_elements = 0;

	bool operator==(const UniformFill&) const = default;
};

struct ResourceSnapshot {
	std::vector<DescriptorValue> buffers;
	std::vector<DescriptorValue> images;
	std::vector<DescriptorValue> samplers;
	std::vector<uint32_t>        flattened_srt;
	std::vector<uint32_t>        user_data;
	std::vector<std::pair<uint64_t, uint64_t>> specialization_reads;
	UniformFill                 uniform_fill;
	// A walked descriptor count depends on the dispatch's workgroup counts.
	bool                        workgroup_counts = false;
	bool operator==(const ResourceSnapshot&) const = default;
};

// Copies everything but the specialization reads: those of `to` end empty and keep their memory.
// Binds every field: one added later fails to compile here until it is copied.
inline void CopySnapshotWithoutReads(ResourceSnapshot& to, const ResourceSnapshot& from) {
	const auto& [buffers, images, samplers, flattened_srt, user_data, reads, uniform_fill, workgroup_counts] = from;
	(void)reads;
	to.buffers       = buffers;
	to.images        = images;
	to.samplers      = samplers;
	to.flattened_srt = flattened_srt;
	to.user_data     = user_data;
	to.specialization_reads.clear();
	to.uniform_fill     = uniform_fill;
	to.workgroup_counts = workgroup_counts;
}

// Gives `to` the content of `from`, whose own content is lost: the two trade their memory when the memory
// `from` gets back holds as much, so that refilling it for the same program allocates nothing. True when traded.
// Memory above 2 KiB is not traded: a large table would in time grow the snapshot of every program.
template <class T>
bool TradeVector(std::vector<T>& to, std::vector<T>& from) {
	constexpr size_t MaxTraded = 2048 / sizeof(T);
	if (from.size() <= MaxTraded) {
		if (to.capacity() > MaxTraded) std::vector<T>().swap(to);
		if (to.capacity() >= from.size()) {
			to.swap(from);
			return true;
		}
	}
	to = from;
	return false;
}

// `to` = `from`, by trading memory (KYTY_QUEUED_STATE_SWAP): `from` must be rewritten whole before it is read
// again, as MaterializeResources does. The specialization reads are copied, or left out (`with_reads` false):
// they are the largest list, and `from` keeps refilling memory its own thread last wrote. Returns the vectors traded.
inline uint32_t TradeSnapshot(ResourceSnapshot& to, ResourceSnapshot& from, bool with_reads) {
	auto& [buffers, images, samplers, flattened_srt, user_data, reads, uniform_fill, workgroup_counts] = from;
	uint32_t traded = 0;
	traded += TradeVector(to.buffers, buffers) ? 1u : 0u;
	traded += TradeVector(to.images, images) ? 1u : 0u;
	traded += TradeVector(to.samplers, samplers) ? 1u : 0u;
	traded += TradeVector(to.flattened_srt, flattened_srt) ? 1u : 0u;
	traded += TradeVector(to.user_data, user_data) ? 1u : 0u;
	if (with_reads) {
		to.specialization_reads = reads;
	} else {
		to.specialization_reads.clear();
	}
	to.uniform_fill     = uniform_fill;
	to.workgroup_counts = workgroup_counts;
	return traded;
}

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif // EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCESNAPSHOT_H_
