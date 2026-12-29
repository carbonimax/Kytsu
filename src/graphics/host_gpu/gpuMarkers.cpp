#include "graphics/host_gpu/gpuMarkers.h"

#include "common/logging/log.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

namespace Libs::Graphics::GpuMarkers {

namespace {

struct StreamState {
	Ring              ring;
	vk::CommandBuffer command;
	uint64_t          tick = 0;
	// Read back at every new command buffer, to know that the numbers can be trusted.
	uint32_t started       = 0;
	uint32_t finished      = 0;
	uint32_t max_in_flight = 0;
	uint32_t backwards     = 0;
};

struct State {
	VmaAllocator             allocator  = nullptr;
	VkBuffer                 buffer     = VK_NULL_HANDLE;
	VmaAllocation            allocation = nullptr;
	const volatile uint32_t* words      = nullptr; // per stream: last started, last finished
	std::mutex               mutex;
	std::array<StreamState, static_cast<size_t>(Stream::Count)> streams;

	[[nodiscard]] uint32_t Started(size_t stream) const { return words[stream * 2]; }
	[[nodiscard]] uint32_t Finished(size_t stream) const { return words[stream * 2 + 1]; }
};

std::unique_ptr<State> g_state;

void Write(vk::CommandBuffer command, vk::PipelineStageFlagBits stage, size_t word, uint32_t id) {
	command.writeBufferMarkerAMD(stage, g_state->buffer, word * sizeof(uint32_t), id);
}

} // namespace

bool Requested() {
	const char* value = std::getenv("KYTY_GPU_MARKERS");
	return value != nullptr && std::strcmp(value, "1") == 0;
}

void Init(VmaAllocator allocator, bool extension_enabled) {
	if (!extension_enabled) {
		Log::WriteToConsoleAndLog("GPU markers: off, the driver has no VK_AMD_buffer_marker\n");
		return;
	}
	auto               state = std::make_unique<State>();
	VkBufferCreateInfo buffer_info {};
	buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	buffer_info.size  = state->streams.size() * 2 * sizeof(uint32_t);
	buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo alloc_info {};
	alloc_info.usage = VMA_MEMORY_USAGE_AUTO;
	alloc_info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	alloc_info.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VmaAllocationInfo allocation_info {};
	if (vmaCreateBuffer(allocator, &buffer_info, &alloc_info, &state->buffer, &state->allocation,
	                    &allocation_info) != VK_SUCCESS) {
		Log::WriteToConsoleAndLog("GPU markers: off, no memory for them\n");
		return;
	}
	std::memset(allocation_info.pMappedData, 0, buffer_info.size);
	state->words     = static_cast<const volatile uint32_t*>(allocation_info.pMappedData);
	state->allocator = allocator;
	g_state          = std::move(state);
	g_enabled        = true;
	Log::WriteToConsoleAndLog("GPU markers: on (slower: two GPU writes per draw or dispatch)\n");
}

void Shutdown() {
	if (g_state == nullptr) {
		return;
	}
	g_enabled = false;
	vmaDestroyBuffer(g_state->allocator, g_state->buffer, g_state->allocation);
	g_state.reset();
}

void SetCommandBuffer(Stream stream, vk::CommandBuffer command, uint64_t tick) {
	if (!g_enabled) {
		return;
	}
	const auto      index = static_cast<size_t>(stream);
	std::lock_guard lock(g_state->mutex);
	auto&           state    = g_state->streams[index];
	const auto      finished = g_state->Finished(index);
	const auto      started  = g_state->Started(index);
	const auto      before   = [](uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) < 0; };
	if (before(finished, state.finished) || before(started, state.started) || before(started, finished)) {
		state.backwards++;
	}
	state.started       = started;
	state.finished      = finished;
	state.max_in_flight = std::max(state.max_in_flight, state.ring.Last() - finished);
	state.command       = command;
	state.tick          = tick;
}

std::string Report() {
	if (g_state == nullptr) {
		return "KYTY_GPU_MARKERS=1 names the GPU commands that were running at a device loss "
		       "(slower, needs VK_AMD_buffer_marker)\n";
	}
	std::string     text;
	bool            running = false;
	std::lock_guard lock(g_state->mutex);
	for (size_t i = 0; i < g_state->streams.size(); i++) {
		const auto& state    = g_state->streams[i];
		const auto  finished = g_state->Finished(i);
		const auto  started  = g_state->Started(i);
		running              = running || started != finished;
		text += std::string("GPU markers, ") + (i == 0 ? "rendering" : "presentation") + " (at most " +
		        std::to_string(state.max_in_flight) + " in flight, " + std::to_string(Ring::SIZE) +
		        " kept, " + std::to_string(state.backwards) + " read out of order):\n" +
		        state.ring.Describe(started, finished);
	}
	if (running) {
		text += "\tKYTY_SHADER_DUMP_HASH=<hash> with KYTY_SHADER_STORE=0 writes one of these shaders on the "
		        "next run\n";
	}
	return text;
}

void Mark::Begin(const char* kind, const Shaders& shaders) {
	std::lock_guard lock(g_state->mutex);
	for (size_t i = 0; i < g_state->streams.size(); i++) {
		auto& state = g_state->streams[i];
		if (state.command == m_command) {
			m_stream = static_cast<Stream>(i);
			m_id     = state.ring.Add(kind, shaders, state.tick);
			Write(m_command, vk::PipelineStageFlagBits::eTopOfPipe, i * 2, m_id);
			return;
		}
	}
}

void Mark::End() const {
	Write(m_command, vk::PipelineStageFlagBits::eBottomOfPipe, static_cast<size_t>(m_stream) * 2 + 1, m_id);
}

} // namespace Libs::Graphics::GpuMarkers
