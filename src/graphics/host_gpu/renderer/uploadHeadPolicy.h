#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADPOLICY_H_

#include <cstddef>
#include <cstdint>
#include <vector>

// KYTY_UPLOAD_HEAD=1 (default, 0 = off): an upload of CPU data into a cached buffer whose bytes no
// earlier command of the same command buffer reads or writes is recorded in a small command buffer
// that the same submission runs first, instead of between two draws or dispatches. In place, each
// group of uploads waits for all earlier work and holds back all later work, so it separates
// dispatches that could overlap (dispatchChainPolicy.h) and ends the open rendering pass.
// Moving the copy is only valid while the log below holds every range of a cached buffer that the
// commands recorded so far may use. Rule for new code: a command that uses a cached buffer without
// going through BufferCache::ObtainBuffer or ObtainBufferForImage, or past the range it asked them for, must
// call BufferCache::NoteTouch. KYTY_UPLOAD_HEAD=2 finds a forgotten one (uploadHeadCheck.h).
namespace Libs::Graphics::UploadHead {

enum class Use : uint8_t {
	Free,    // no earlier command of the command buffer uses the range
	Touched, // one may read or write it
	Unknown, // a shader read or wrote by address (any range), or the log is full
};

// Guest ranges of cached buffers (which never overlap) used by the current command buffer.
class TouchLog {
public:
	// Above this, no upload moves until the next command buffer.
	static constexpr size_t MaxRanges = 4096;

	void Note(uint64_t begin, uint64_t end) {
		// The same range bound again by one operation: most repeats.
		if (m_ranges.size() > m_operation && m_ranges.back().begin <= begin && end <= m_ranges.back().end) {
			return;
		}
		m_unknown |= m_ranges.size() >= MaxRanges;
		m_ranges.push_back({begin, end});
	}
	void NoteAll() noexcept { m_unknown = true; }

	[[nodiscard]] Use Find(uint64_t begin, uint64_t end) const noexcept {
		if (m_unknown) {
			return Use::Unknown;
		}
		bool touched = false;
		for (const auto& range: m_ranges) {
			touched |= (begin < range.end) & (range.begin < end);
		}
		return touched ? Use::Touched : Use::Free;
	}

	// A draw or dispatch starts: everything the previous one bound is recorded by now.
	void StartOperation() noexcept {
		if (m_unknown) {
			m_ranges.clear();
		}
		m_operation = m_ranges.size();
	}
	// A new command buffer. A submission inside an operation (a staging ring that wraps) leaves the
	// commands that use its earlier bindings to the new command buffer: their ranges stay. An
	// address reader notes itself when its page table is bound, so when it is recorded.
	void Restart() {
		m_ranges.erase(m_ranges.begin(), m_ranges.begin() + static_cast<std::ptrdiff_t>(m_operation));
		m_operation = 0;
		m_unknown   = false;
	}

	[[nodiscard]] size_t Size() const noexcept { return m_ranges.size(); }

private:
	struct Range {
		uint64_t begin;
		uint64_t end; // exclusive
	};
	std::vector<Range> m_ranges;
	size_t             m_operation = 0; // ranges before this one belong to finished operations
	bool               m_unknown   = false;
};

} // namespace Libs::Graphics::UploadHead

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_UPLOADHEADPOLICY_H_
