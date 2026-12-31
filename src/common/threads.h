#ifndef KYTY_COMMON_THREADS_H_
#define KYTY_COMMON_THREADS_H_

#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
#include <condition_variable>
#include <mutex>
#endif

namespace Common {

void InitializeThreads();
// Asks the OS to run this process at full speed even when its window is not in front.
// False if the OS refused; true where there is nothing to ask.
bool DisablePowerThrottling();

using wait_poll_func_t = void (*)();

namespace Thread {

void SleepMicro(uint32_t micros);
void SleepNano(uint64_t nanos);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// SleepNano that an APC ends early.
void SleepNanoInterruptible(uint64_t nanos);
#endif
bool IsMainThread();
// Host logical CPU the calling thread runs on; 0 if the platform cannot tell.
uint32_t GetCurrentCpu();
// Unique per thread; never reused by another thread.
int GetThreadIdUnique();

} // namespace Thread

using thread_func_t = void (*)(void*);
// Runs func(arg) to completion on a temporary thread with at least stack_bytes of stack.
// For deeply recursive work (e.g. large linked shaders) that would overflow a default thread stack.
void RunWithStack(size_t stack_bytes, thread_func_t func, void* arg);

// Recursive.
class Mutex {
public:
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	Mutex();
	~Mutex();

	void Lock();
	void Unlock();
	bool TryLock();

	KYTY_CLASS_NO_COPY(Mutex);

private:
	// A CRITICAL_SECTION.
	alignas(8) unsigned char m_cs[40];
#else
	void Lock() { m_mutex.lock(); }
	void Unlock() { m_mutex.unlock(); }
	bool TryLock() { return m_mutex.try_lock(); }

private:
	std::recursive_mutex m_mutex;
#endif

	friend class CondVar;
};

class CondVar {
public:
	CondVar() = default;

	void Wait(Mutex* mutex);
	bool WaitFor(Mutex* mutex, uint32_t micros);
	// WaitFor for a wait that checks its condition again: calls the poll callback if it polls every wait.
	void WaitForPolled(Mutex* mutex, uint32_t micros);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	void Signal();
	void SignalAll();
#else
	void Signal() { m_cv.notify_one(); }
	void SignalAll() { m_cv.notify_all(); }
#endif

	// every_wait: also for timed waits, waits that are woken and Common::WaitPolled.
	static void SetWaitPollCallback(wait_poll_func_t callback, bool every_wait = false);
	static bool PollsEveryWait();
	static void Poll();

	KYTY_CLASS_NO_COPY(CondVar);

private:
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// A CONDITION_VARIABLE, whose initial state is zero.
	void* m_cv = nullptr;
#else
	std::condition_variable_any m_cv;
#endif
};

class LockGuard {
public:
	using mutex_type = Mutex;

	// NOLINTNEXTLINE(google-runtime-references)
	explicit LockGuard(mutex_type& m): m_mutex(m) { m_mutex.Lock(); }

	~LockGuard() { m_mutex.Unlock(); }

	KYTY_CLASS_NO_COPY(LockGuard);

private:
	mutex_type& m_mutex;
};

} // namespace Common

#endif /* KYTY_COMMON_THREADS_H_ */
