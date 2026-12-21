#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_ADAPTIVESPIN_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_ADAPTIVESPIN_H_

#include <chrono>
#include <cstdint>
#include <thread>

namespace Libs::Graphics {

// Short active wait before a blocking one. The budget doubles up to 96 us when polling was enough
// and halves when it was not; under 12 us only one wait in eight tries again. One thread.
class AdaptiveSpin {
public:
	// True: `done` returned true within the budget.
	template <typename Done>
	bool Until(Done&& done) {
		if (m_budget_us < kMinUs && ++m_skipped < kProbeEvery) {
			return false;
		}
		m_skipped           = 0;
		const auto budget   = m_budget_us < kMinUs ? kMaxUs : m_budget_us;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(budget);
		do {
			if (done()) {
				m_budget_us = budget * 2 < kMaxUs ? budget * 2 : kMaxUs;
				return true;
			}
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now() < deadline);
		m_budget_us /= 2;
		return false;
	}

	static constexpr uint32_t kMaxUs      = 96;
	static constexpr uint32_t kMinUs      = 12;
	static constexpr uint32_t kProbeEvery = 8;

private:
	uint32_t m_budget_us = kMaxUs;
	uint32_t m_skipped   = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_ADAPTIVESPIN_H_
