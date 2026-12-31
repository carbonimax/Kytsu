#include "common/threads.h"

#include "common/assert.h"
#include "common/interruptibleWait.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono> // IWYU pragma: keep
#include <ctime>
#include <memory>
#include <thread>

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
#include <climits> // PTHREAD_STACK_MIN on some libcs
#include <pthread.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sched.h>
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
// IWYU pragma: no_include <winbase.h>
constexpr DWORD KYTY_CS_SPIN_COUNT = 4000;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// High-resolution waitable timers need Windows 10 1803, the floor MapViewOfFile3 already sets.
static void SleepHighResolution100ns(uint64_t units_100ns, bool alertable = false) {
	if (units_100ns == 0) {
		return;
	}
	// Closed when the thread exits.
	thread_local std::unique_ptr<void, decltype(&CloseHandle)> idle_timer {nullptr, &CloseHandle};
	// Taken while in use: a signal handler can sleep in the middle of the sleep it interrupted.
	auto timer = std::move(idle_timer);
	if (timer == nullptr) {
		timer.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
		                                   TIMER_ALL_ACCESS));
	}
	LARGE_INTEGER due_time {};
	due_time.QuadPart = -static_cast<LONGLONG>(units_100ns);
	if (SetWaitableTimerEx(timer.get(), &due_time, 0, nullptr, nullptr, nullptr, 0) != 0) {
		WaitForSingleObjectEx(timer.get(), INFINITE, alertable ? TRUE : FALSE);
	}
	idle_timer = std::move(timer);
}

// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <synchapi.h>
// IWYU pragma: no_include <minwinbase.h>
// IWYU pragma: no_include <errhandlingapi.h>
// IWYU pragma: no_include <winerror.h>

static CRITICAL_SECTION* ToCs(unsigned char* storage) {
	return reinterpret_cast<CRITICAL_SECTION*>(storage);
}

static CONDITION_VARIABLE* ToCv(void** storage) {
	return reinterpret_cast<CONDITION_VARIABLE*>(storage);
}

#endif

namespace Common {

static wait_poll_func_t g_cond_wait_poll_callback = nullptr;
static bool             g_cond_poll_every_wait    = false;

static std::thread::id g_main_thread;

static thread_local WaitSlot* g_wait_slot = nullptr;

void WaitSlot::SetCurrent(WaitSlot* slot) {
	g_wait_slot = slot;
}

void WaitSlot::Interrupt() {
	std::lock_guard lock(m_mutex); // keeps the thread, and so the object, in the wait
	if (m_wake != nullptr) {
		m_wake(m_object);
	}
}

InterruptibleWait::InterruptibleWait(void (*wake)(void* object), void* object): m_slot(g_wait_slot) {
	if (m_slot != nullptr) {
		std::lock_guard lock(m_slot->m_mutex);
		m_slot->m_wake   = wake;
		m_slot->m_object = object;
	}
}

InterruptibleWait::~InterruptibleWait() {
	if (m_slot != nullptr) {
		std::lock_guard lock(m_slot->m_mutex);
		m_slot->m_wake = nullptr;
	}
}

void InitializeThreads() {
	g_main_thread = std::this_thread::get_id();
}

bool DisablePowerThrottling() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Left alone, Windows 11 lowers the quality of service of a process whose window is behind others.
	PROCESS_POWER_THROTTLING_STATE state {};
	state.Version     = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
	return SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state,
	                             sizeof(state)) != 0;
#else
	return true;
#endif
}

void Thread::SleepMicro(uint32_t micros) {
	SleepNano(uint64_t {micros} * 1000);
}

void Thread::SleepNano(uint64_t nanos) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	SleepHighResolution100ns((nanos + 99) / 100);
#elif defined(__APPLE__) // no clock_nanosleep
	std::this_thread::sleep_for(std::chrono::nanoseconds(nanos));
#else
	if (nanos == 0) {
		return;
	}
	constexpr uint64_t NANOS_PER_SEC = 1000000000;
	// An absolute deadline preserves the requested sleep across signal interruptions.
	timespec deadline {};
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	auto target_nsec = static_cast<uint64_t>(deadline.tv_nsec) + nanos;
	deadline.tv_sec += static_cast<time_t>(target_nsec / NANOS_PER_SEC);
	deadline.tv_nsec = static_cast<long>(target_nsec % NANOS_PER_SEC);
	while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, nullptr) == EINTR) {
	}
#endif
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
void Thread::SleepNanoInterruptible(uint64_t nanos) {
	SleepHighResolution100ns((nanos + 99) / 100, true);
}
#endif

bool Thread::IsMainThread() {
	return g_main_thread == std::this_thread::get_id();
}

uint32_t Thread::GetCurrentCpu() {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return static_cast<uint32_t>(GetCurrentProcessorNumber());
#elif defined(__linux__)
	const int cpu = sched_getcpu();
	return cpu >= 0 ? static_cast<uint32_t>(cpu) : 0;
#else
	return 0;
#endif
}

int Thread::GetThreadIdUnique() {
	static std::atomic<int> counter = 0;
	static thread_local int tid     = ++counter;
	return tid;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
Mutex::Mutex() {
	static_assert(sizeof(CRITICAL_SECTION) == sizeof(m_cs) &&
	              alignof(CRITICAL_SECTION) <= alignof(Mutex));
	InitializeCriticalSectionAndSpinCount(ToCs(m_cs), KYTY_CS_SPIN_COUNT);
}

Mutex::~Mutex() {
	DeleteCriticalSection(ToCs(m_cs));
}

void Mutex::Lock() {
	EnterCriticalSection(ToCs(m_cs));
}

void Mutex::Unlock() {
	LeaveCriticalSection(ToCs(m_cs));
}

bool Mutex::TryLock() {
	return TryEnterCriticalSection(ToCs(m_cs)) != 0;
}

void CondVar::Signal() {
	WakeConditionVariable(ToCv(&m_cv));
}

void CondVar::SignalAll() {
	WakeAllConditionVariable(ToCv(&m_cv));
}
#endif

void CondVar::Wait(Mutex* mutex) {
	auto* callback = g_cond_wait_poll_callback;
	if (callback == nullptr) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		SleepConditionVariableCS(ToCv(&m_cv), ToCs(mutex->m_cs), INFINITE);
#else
		m_cv.wait(mutex->m_mutex);
#endif
	} else if (!WaitFor(mutex, 10000) || g_cond_poll_every_wait) {
		mutex->Unlock();
		callback();
		mutex->Lock();
	}
}

void CondVar::SetWaitPollCallback(wait_poll_func_t callback, bool every_wait) {
	g_cond_wait_poll_callback = callback;
	g_cond_poll_every_wait    = every_wait;
}

bool CondVar::PollsEveryWait() {
	return g_cond_poll_every_wait;
}

void CondVar::Poll() {
	if (g_cond_wait_poll_callback != nullptr) {
		g_cond_wait_poll_callback();
	}
}

void CondVar::WaitForPolled(Mutex* mutex, uint32_t micros) {
	if (g_cond_poll_every_wait && micros > 10000) {
		Wait(mutex);
	} else {
		WaitFor(mutex, micros);
	}
}

bool CondVar::WaitFor(Mutex* mutex, uint32_t micros) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const InterruptibleWait interruptible(
	    [](void* cv) { WakeAllConditionVariable(static_cast<CONDITION_VARIABLE*>(cv)); }, ToCv(&m_cv));
	return SleepConditionVariableCS(ToCv(&m_cv), ToCs(mutex->m_cs),
	                                micros < 1000 ? 1 : micros / 1000) != 0 ||
	       GetLastError() != ERROR_TIMEOUT;
#else
	return m_cv.wait_for(mutex->m_mutex, std::chrono::microseconds(micros)) ==
	       std::cv_status::no_timeout;
#endif
}

void RunWithStack(size_t stack_bytes, thread_func_t func, void* arg) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	struct Context {
		thread_func_t func;
		void*         arg;
	} context {func, arg};
	// std::thread cannot choose a stack size. STACK_SIZE_PARAM_IS_A_RESERVATION reserves address
	// space only; pages are committed as the stack grows, so a large value costs little.
	// The caller blocks until the work is done, so `context` can live on its stack.
	auto* handle = ::CreateThread(
	    nullptr, stack_bytes,
	    [](LPVOID param) -> DWORD {
		    auto* context = static_cast<Context*>(param);
		    context->func(context->arg);
		    return 0;
	    },
	    &context, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	EXIT_IF(handle == nullptr);
	::WaitForSingleObject(handle, INFINITE);
	::CloseHandle(handle);
#else
	// Default secondary-thread stacks vary: 8 MB on Linux (from RLIMIT_STACK) but only 512 KB
	// on macOS, so always ask for the size explicitly. The size must be a multiple of the page
	// size on macOS and at least PTHREAD_STACK_MIN everywhere.
	struct Context {
		thread_func_t func;
		void*         arg;
	} context {func, arg};
	const auto page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
	size_t     size = std::max<size_t>(stack_bytes, PTHREAD_STACK_MIN);
	size            = (size + page - 1u) / page * page;
	pthread_attr_t attr;
	EXIT_IF(::pthread_attr_init(&attr) != 0);
	EXIT_IF(::pthread_attr_setstacksize(&attr, size) != 0);
	pthread_t thread {};
	// Linux and macOS map thread stacks lazily, so a large size reserves address space only.
	const int result = ::pthread_create(
	    &thread, &attr,
	    [](void* param) -> void* {
		    auto* context = static_cast<Context*>(param);
		    context->func(context->arg);
		    return nullptr;
	    },
	    &context);
	::pthread_attr_destroy(&attr);
	EXIT_IF(result != 0);
	// The caller blocks until the work is done, so `context` can live on its stack.
	EXIT_IF(::pthread_join(thread, nullptr) != 0);
#endif
}
} // namespace Common
