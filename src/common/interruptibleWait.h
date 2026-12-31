#ifndef KYTY_COMMON_INTERRUPTIBLEWAIT_H_
#define KYTY_COMMON_INTERRUPTIBLEWAIT_H_

#include "common/threads.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace Common {

// The wait a thread is in, for another thread that wants it to end early.
class WaitSlot {
public:
	// Ends the wait of the slot's thread, if it is in one. The wait must check its condition again.
	void Interrupt();
	// Gives the current thread its slot. Without one, waits are not interruptible.
	static void SetCurrent(WaitSlot* slot);

private:
	friend class InterruptibleWait;

	std::mutex m_mutex;
	void (*m_wake)(void* object) = nullptr;
	void* m_object               = nullptr;
};

// Around one wait: what ends it early.
class InterruptibleWait {
public:
	InterruptibleWait(void (*wake)(void* object), void* object);
	explicit InterruptibleWait(std::condition_variable& condition)
	    : InterruptibleWait([](void* object) { static_cast<std::condition_variable*>(object)->notify_all(); },
	                        &condition) {}
	~InterruptibleWait();

	KYTY_CLASS_NO_COPY(InterruptibleWait);

private:
	WaitSlot* m_slot;
};

// condition.wait(lock, ready) that calls the poll callback of CondVar meanwhile, if it polls every wait.
template <typename Ready>
void WaitPolled(std::condition_variable& condition, std::unique_lock<std::mutex>& lock, Ready ready,
                std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) {
	if (!CondVar::PollsEveryWait()) {
		if (deadline == std::chrono::steady_clock::time_point::max()) {
			condition.wait(lock, ready);
		} else {
			condition.wait_until(lock, deadline, ready);
		}
		return;
	}
	while (!ready()) {
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline) {
			return;
		}
		{
			const InterruptibleWait interruptible(condition);
			condition.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(10)));
		}
		lock.unlock();
		CondVar::Poll();
		lock.lock();
	}
}

} // namespace Common

#endif // KYTY_COMMON_INTERRUPTIBLEWAIT_H_
