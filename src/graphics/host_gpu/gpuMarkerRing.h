#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERRING_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERRING_H_

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace Libs::Graphics::GpuMarkers {

// Hashes of a command's shaders, 0 for none.
using Shaders = std::array<uint64_t, 4>;

// The last marked commands of one command stream, by number (no GPU: the numbers the GPU reached are
// arguments). Numbers wrap around, so they are only compared by difference; 0 is "nothing yet".
class Ring {
public:
	static constexpr uint32_t SIZE   = 1u << 16u;
	static constexpr uint32_t LISTED = 32;

	explicit Ring(uint32_t last = 0): m_entries(SIZE), m_last(last) {}

	uint32_t Add(const char* kind, const Shaders& shaders, uint64_t tick) {
		m_last++;
		m_entries[m_last % SIZE] = {m_last, kind, shaders, tick};
		return m_last;
	}
	[[nodiscard]] uint32_t Last() const { return m_last; }

	// Start markers run ahead of the work, so this names every command that can be at fault, never one.
	[[nodiscard]] std::string Describe(uint32_t started, uint32_t finished) const {
		std::string text = "\tlast recorded: " + Name(m_last) + "\n\tlast started: " + Name(started) +
		                   "\n\tlast finished: " + Name(finished) + "\n";
		const auto  unfinished = static_cast<int32_t>(started - finished);
		if (finished == m_last) {
			return text + "\tevery marked command finished\n";
		}
		if (unfinished <= 0) {
			return text + "\tno marked command was running; the next one is " + Name(finished + 1) + "\n";
		}
		text += "\tstarted and not finished: " + std::to_string(unfinished) +
		        ", oldest first. The fault is in one of them or in unmarked work around them:\n";
		const uint32_t listed = std::min(static_cast<uint32_t>(unfinished), LISTED);
		for (uint32_t i = 1; i <= listed; i++) {
			text += "\t\t" + Name(finished + i) + "\n";
		}
		if (const auto more = static_cast<uint32_t>(unfinished) - listed; more != 0) {
			text += "\t\t... and " + std::to_string(more) + " more\n";
		}
		return text;
	}

private:
	struct Entry {
		uint32_t    id   = 0;
		const char* kind = nullptr; // string literal
		Shaders     shaders {};
		uint64_t    tick = 0;
	};

	[[nodiscard]] std::string Name(uint32_t id) const {
		const auto& entry = m_entries[id % SIZE];
		if (entry.kind == nullptr) {
			return "none";
		}
		std::string text = "#" + std::to_string(id);
		if (entry.id != id) {
			return text + " (overwritten)";
		}
		text += std::string(" ") + entry.kind + " submission=" + std::to_string(entry.tick);
		for (const auto hash: entry.shaders) {
			if (hash != 0) {
				char part[32];
				std::snprintf(part, sizeof(part), " 0x%016" PRIx64, hash);
				text += part;
			}
		}
		return text;
	}

	std::vector<Entry> m_entries;
	uint32_t           m_last;
};

} // namespace Libs::Graphics::GpuMarkers

#endif /* EMULATOR_SRC_GRAPHICS_HOST_GPU_GPUMARKERRING_H_ */
