#include "kernel/eventQueue.h"
#include "kernel/syncTrace.h"

#include <optional>

#include "common/assert.h"
#include "common/common.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "kernel/descriptors.h"
#include "libs/errno.h"
#include "libs/libs.h"
#if defined(KYTY_FEX_GUEST)
#include "kernel/syncOnAddress.h"

#include <atomic>
#endif

#include <algorithm>
#include <list>
#include <unordered_map>
#include <vector>

namespace Libs::LibKernel::EventQueue {

LIB_NAME("libkernel", "libkernel");

constexpr uint16_t EV_ADD     = 0x01;
constexpr uint16_t EV_ONESHOT = 0x10;
constexpr uint16_t EV_CLEAR   = 0x20;
constexpr uint16_t EV_ERROR   = 0x4000;

static std::unordered_map<KernelEqueue, KernelEqueueRef> g_equeues;
static Common::Mutex                                     g_equeues_mutex;
static uint64_t                                          g_next_equeue = 1;

class KernelEqueuePrivate {
public:
	explicit KernelEqueuePrivate(KernelEqueue handle): m_handle(handle) {}
	virtual ~KernelEqueuePrivate();

	KYTY_CLASS_NO_COPY(KernelEqueuePrivate);

	[[nodiscard]] const std::string& GetName() const { return m_name; }
	void                             SetName(const std::string& m_name) { this->m_name = m_name; }

	int AddEvent(const KernelEqueueEvent& event);
	int TriggerEvent(uintptr_t ident, int16_t filter, void* trigger_data);
	int DeleteEvent(uintptr_t ident, int16_t filter);

	int  GetTriggeredEvents(KernelEvent* ev, int num);
	int  WaitForEvents(KernelEvent* ev, int num, uint32_t micros);
#if defined(KYTY_FEX_GUEST)
	// gen (optional): the wake generation seen under the queue mutex, before the poll; a later producer changes it.
	// timer_wait_ns (optional): on an empty poll, the time to the nearest queue timer (UINT64_MAX: none).
	std::optional<int> PollEventsPinned(KernelEvent* ev, int num, uint32_t* gen = nullptr, uint64_t* timer_wait_ns = nullptr) {
		if (!m_mutex.TryLock()) return std::nullopt;
		struct Unlock { Common::Mutex& mutex; ~Unlock() { mutex.Unlock(); } } unlock {m_mutex};
		if (gen != nullptr) *gen = wake_gen.load(std::memory_order_relaxed);
		const int ret = GetTriggeredEvents(ev, num);
		if (timer_wait_ns != nullptr) {
			uint32_t micros = 0;
			*timer_wait_ns = ret == 0 && GetNextTimerWaitMicros(Common::SteadyNs(), &micros) ? uint64_t(micros) * 1000u : UINT64_MAX;
		}
		return ret;
	}
	// Bumped under m_mutex at each condition variable signal; host sleepers of KernelWaitEqueuePinned (exact mode,
	// counted in gen_waiters around their wait) compare it with the value seen in their last poll.
	std::atomic<uint32_t> wake_gen {0};
	std::atomic<uint32_t> gen_waiters {0};
#endif
	void Close();

private:
	// Caller holds m_mutex: a waiter that saw the old generation under it is woken, one that polls later sees the change.
	void BumpWakeGen() {
#if defined(KYTY_FEX_GUEST)
		wake_gen.fetch_add(1, std::memory_order_release);
		if (gen_waiters.load(std::memory_order_acquire) != 0) {
			(void)SyncOnAddress::HostWakeWord(static_cast<void*>(&wake_gen), sizeof(uint32_t), true);
		}
#endif
	}
	void TriggerExpiredTimers(uint64_t now_ns);
	bool GetNextTimerWaitMicros(uint64_t now_ns, uint32_t* wait_micros) const;

	std::list<KernelEqueueEvent> m_events;
	Common::Mutex                m_mutex;
	Common::CondVar              m_cond_var;
	std::string                  m_name;
	KernelEqueue                 m_handle = KERNEL_EQUEUE_INVALID;
	bool                         m_closed = false;
};

KernelEqueuePrivate::~KernelEqueuePrivate() {
	Close();
}

void KernelEqueuePrivate::Close() {
	Common::LockGuard lock(m_mutex);

	if (m_closed) {
		return;
	}
	m_closed = true;
	for (auto& event: m_events) {
		if (event.filter.delete_event_func != nullptr) {
			auto owner = event.filter.owner;
			event.filter.delete_event_func(m_handle, &event);
		}
	}
	m_events.clear();
	BumpWakeGen();
	m_cond_var.SignalAll();
}

int KernelEqueuePrivate::GetTriggeredEvents(KernelEvent* ev, int num) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(num < 1);
	if (m_closed) {
		return KERNEL_ERROR_EBADF;
	}

	TriggerExpiredTimers(Common::SteadyNs());

	int                          ret = 0;
	std::list<KernelEqueueEvent> levels;

	for (auto it = m_events.begin(); it != m_events.end();) {
		auto& event = *it;
		bool  erase = false;
		bool  level = false;
		while (event.triggered) {
			ev[ret++] = event.event;
			if ((event.event.flags & EV_ONESHOT) != 0) {
				erase = true;
				break;
			}

			if (event.filter.reset_func != nullptr) {
				event.filter.reset_func(&event);
			} else if ((event.event.flags & EV_CLEAR) != 0) {
				event.triggered    = false;
				event.event.fflags = 0;
				event.event.data   = 0;
			}

			if (!event.pending_events.empty()) {
				event.event = event.pending_events.front();
				event.pending_events.pop_front();
				event.triggered = true;
			} else {
				// A persistent level is delivered again by the next wait, not this batch.
				level = event.triggered;
				break;
			}

			if (ret >= num) {
				break;
			}
		}
		const auto next = std::next(it);
		if (erase) {
			m_events.erase(it);
		} else if (level) {
			levels.splice(levels.end(), m_events, it);
		}
		it = next;
		if (ret >= num) {
			break;
		}
	}
	m_events.splice(m_events.end(), levels);

	return ret;
}

void KernelEqueuePrivate::TriggerExpiredTimers(uint64_t now_ns) {
	for (auto& event: m_events) {
		if (event.deadline_ns != 0 && event.deadline_ns <= now_ns) {
			if (event.event.filter == KERNEL_EVFILT_TIMER) {
				const auto count = event.interval_ns == 0 ? !event.triggered :
				    1 + (now_ns - event.deadline_ns) / event.interval_ns;
				event.event.data += static_cast<intptr_t>(count);
				event.deadline_ns += count * event.interval_ns;
			}
			event.triggered = true;
		}
	}
}

bool KernelEqueuePrivate::GetNextTimerWaitMicros(uint64_t now_ns, uint32_t* wait_micros) const {
	EXIT_IF(wait_micros == nullptr);

	uint64_t nearest_deadline = UINT64_MAX;
	for (const auto& event: m_events) {
		if (!event.triggered && event.deadline_ns != 0) {
			nearest_deadline = std::min(nearest_deadline, event.deadline_ns);
		}
	}
	if (nearest_deadline == UINT64_MAX) {
		return false;
	}

	const auto remaining_ns = nearest_deadline > now_ns ? nearest_deadline - now_ns : 0;
	const auto rounded_us   = std::max<uint64_t>(1, (remaining_ns + 999u) / 1000u);
	*wait_micros            = static_cast<uint32_t>(std::min<uint64_t>(rounded_us, UINT32_MAX));
	return true;
}

int KernelEqueuePrivate::WaitForEvents(KernelEvent* ev, int num, uint32_t micros) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(num < 1);
	if (m_closed) {
		return KERNEL_ERROR_EBADF;
	}

	uint32_t      elapsed = 0;
	Common::Timer t;
	std::optional<SyncTrace::Wait> trace;

	for (;;) {
		int ret = GetTriggeredEvents(ev, num);

		if (ret != 0 || (elapsed >= micros && micros != 0)) {
			if (trace && ret == 0) trace->SetResult(1);
			return ret;
		}
		if (!trace && SyncTrace::Enabled()) {
			trace.emplace(SyncTrace::Kind::Equeue, this, m_name.c_str(), 0,
			              micros == 0 ? -1 : static_cast<int64_t>(micros));
		}

		uint32_t   timer_wait = 0;
		const bool has_timer  = GetNextTimerWaitMicros(Common::SteadyNs(), &timer_wait);
		if (micros == 0 && !has_timer) {
			m_cond_var.Wait(&m_mutex);
		} else {
			const auto external_wait = micros != 0 ? micros - elapsed : UINT32_MAX;
			m_cond_var.WaitFor(&m_mutex,
			                   has_timer ? std::min(external_wait, timer_wait) : external_wait);
		}

		elapsed = static_cast<uint32_t>(t.GetTimeS() * 1000000.0);
	}

	return 0;
}

int KernelEqueuePrivate::AddEvent(const KernelEqueueEvent& event) {
	Common::LockGuard lock(m_mutex);

	if (m_closed) {
		return KERNEL_ERROR_EBADF;
	}
	auto it = std::find_if(m_events.begin(), m_events.end(),
	                       [ident = event.event.ident, filter = event.event.filter](const auto& e) {
		                       return e.event.ident == ident && e.event.filter == filter;
	                       });
	if (it != m_events.end()) {
		TriggerExpiredTimers(Common::SteadyNs());
		it->deadline_ns = event.deadline_ns;
		it->interval_ns = event.interval_ns;
		it->event.udata = event.event.udata;
		for (auto& pending: it->pending_events) {
			pending.udata = event.event.udata;
		}
	} else {
		m_events.push_back(event);
	}

	BumpWakeGen();
	m_cond_var.Signal();
	return OK;
}

int KernelEqueuePrivate::TriggerEvent(uintptr_t ident, int16_t filter, void* trigger_data) {
	Common::LockGuard lock(m_mutex);

	if (m_closed) {
		return KERNEL_ERROR_EBADF;
	}
	auto it = std::find_if(m_events.begin(), m_events.end(), [ident, filter](const auto& e) {
		return e.event.ident == ident && e.event.filter == filter;
	});
	if (it != m_events.end()) {
		auto&      event = *it;
		const bool idle  = !event.triggered;

		if (event.filter.trigger_func != nullptr) {
			event.filter.trigger_func(&event, trigger_data);
		} else {
			event.triggered = true;
		}
		SyncTrace::Wake(SyncTrace::Kind::Equeue, this, m_name.c_str(),
		                (static_cast<uint64_t>(static_cast<uint16_t>(filter)) << 48u) | ident, 0);
		if (idle) {
			m_events.splice(m_events.end(), m_events, it);
		}

		BumpWakeGen();
		m_cond_var.Signal();

		return OK;
	}

	return KERNEL_ERROR_ENOENT;
}

static void UserEventTriggerFunc(KernelEqueueEvent* event, void* trigger_data) {
	EXIT_IF(event == nullptr);
	event->triggered   = true;
	event->event.data  = reinterpret_cast<intptr_t>(trigger_data);
	event->event.udata = trigger_data;
}

static void AmprEventTriggerFunc(KernelEqueueEvent* event, void* trigger_data) {
	EXIT_IF(event == nullptr);
	auto triggered_event = event->event;
	triggered_event.data = static_cast<intptr_t>(reinterpret_cast<uintptr_t>(trigger_data));
	if (event->triggered) {
		event->pending_events.push_back(triggered_event);
	} else {
		event->event     = triggered_event;
		event->triggered = true;
	}
}

static void UserEventResetFunc(KernelEqueueEvent* event) {
	EXIT_IF(event == nullptr);
	if ((event->event.flags & EV_CLEAR) != 0) {
		event->triggered    = false;
		event->event.fflags = 0;
		event->event.data   = 0;
	}
}

int KernelEqueuePrivate::DeleteEvent(uintptr_t ident, int16_t filter) {
	Common::LockGuard lock(m_mutex);

	if (m_closed) {
		return KERNEL_ERROR_EBADF;
	}
	auto it = std::find_if(m_events.begin(), m_events.end(), [ident, filter](const auto& e) {
		return e.event.ident == ident && e.event.filter == filter;
	});
	if (it != m_events.end()) {
		auto& event = *it;

		if (event.filter.delete_event_func != nullptr) {
			auto owner = event.filter.owner;
			event.filter.delete_event_func(m_handle, &event);
		}

		m_events.erase(it);

		return OK;
	}

	return KERNEL_ERROR_ENOENT;
}

KernelEqueueRef KernelPinEqueue(KernelEqueue eq) {
	if (eq == KERNEL_EQUEUE_INVALID) {
		return {};
	}

	Common::LockGuard lock(g_equeues_mutex);
	const auto        entry = g_equeues.find(eq);
	return entry != g_equeues.end() ? entry->second : KernelEqueueRef {};
}

int KYTY_SYSV_ABI KernelCreateEqueue(KernelEqueue* eq, const char* name) {
	PRINT_NAME();

	if (eq == nullptr || name == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	// The handle is (object id << 32) | descriptor.
	const int fd = Descriptors::Allocate();
	{
		Common::LockGuard lock(g_equeues_mutex);
		*eq        = static_cast<KernelEqueue>(g_next_equeue++ << 32 | static_cast<uint32_t>(fd));
		auto owner = std::make_shared<KernelEqueuePrivate>(*eq);
		owner->SetName(std::string(name));
		g_equeues.emplace(*eq, std::move(owner));
	}

	LOGF("\tEqueue create: %s\n", name);

	return OK;
}

int KYTY_SYSV_ABI KernelAddEvent(KernelEqueue eq, const KernelEqueueEvent& event) {
	auto owner = KernelPinEqueue(eq);
	if (!owner) {
		return KERNEL_ERROR_EBADF;
	}

	return owner->AddEvent(event);
}

int KYTY_SYSV_ABI KernelTriggerEvent(KernelEqueue eq, uintptr_t ident, int16_t filter,
                                     void* trigger_data) {
	auto owner = KernelPinEqueue(eq);
	if (!owner) {
		return KERNEL_ERROR_EBADF;
	}

	return owner->TriggerEvent(ident, filter, trigger_data);
}

int KYTY_SYSV_ABI KernelDeleteEvent(KernelEqueue eq, uintptr_t ident, int16_t filter) {
	auto owner = KernelPinEqueue(eq);
	if (!owner) {
		return KERNEL_ERROR_EBADF;
	}

	return owner->DeleteEvent(ident, filter);
}

int KYTY_SYSV_ABI KernelDeleteEqueue(KernelEqueue eq) {
	PRINT_NAME();

	KernelEqueueRef owner;

	{
		Common::LockGuard lock(g_equeues_mutex);
		const auto        entry = g_equeues.find(eq);
		if (entry == g_equeues.end()) {
			return KERNEL_ERROR_EBADF;
		}
		owner = std::move(entry->second);
		g_equeues.erase(entry);
	}
	Descriptors::Release(static_cast<int>(static_cast<uint32_t>(eq)));

	LOGF("\tEqueue delete: %s\n", owner->GetName().c_str());
	owner->Close();

	return OK;
}

#if defined(KYTY_FEX_GUEST)
namespace {
std::atomic<bool> exact_wake {false};
struct PinnedWaitCounters {
	std::atomic<uint64_t> waits {0}, slept {0}, slices {0}, exact {0}, sleep_ns {0}, lock_miss {0};
} pinned_wait;
} // namespace

void SetExactWake(bool on) {
	exact_wake.store(on, std::memory_order_release);
}

PinnedWaitStats TakePinnedWaitStats() {
	auto& c = pinned_wait;
	return {c.waits.exchange(0, std::memory_order_relaxed), c.slept.exchange(0, std::memory_order_relaxed), c.slices.exchange(0, std::memory_order_relaxed),
	        c.exact.exchange(0, std::memory_order_relaxed), c.sleep_ns.exchange(0, std::memory_order_relaxed), c.lock_miss.exchange(0, std::memory_order_relaxed)};
}

std::optional<int> KernelWaitEqueuePinned(const KernelEqueueRef& borrowed, KernelEvent* ev, int num, int* out, const KernelUseconds* timo, bool (*stopping)()) {
	const KernelEqueueRef owner = borrowed;
	if (!owner) return KERNEL_ERROR_EBADF;
	if (ev == nullptr || out == nullptr) return KERNEL_ERROR_EFAULT;
	if (num < 1) return KERNEL_ERROR_EINVAL;
	const bool finite = timo != nullptr;
	const auto timeout = finite ? uint64_t(*timo) : 0;
	// thread model bit 16: sleep on the wake generation, so a producer wakes this waiter at once.
	const bool exact = exact_wake.load(std::memory_order_acquire);
	struct Counted {
		std::atomic<uint32_t>* waiters;
		bool                   slept = false;
		~Counted() {
			if (waiters != nullptr) waiters->fetch_sub(1, std::memory_order_release);
			pinned_wait.waits.fetch_add(1, std::memory_order_relaxed);
			if (slept) pinned_wait.slept.fetch_add(1, std::memory_order_relaxed);
		}
	} counted {exact ? &owner->gen_waiters : nullptr};
	// Before the first poll, so a producer that bumps after the poll's generation read sees this waiter (both under m_mutex).
	if (exact) owner->gen_waiters.fetch_add(1, std::memory_order_acq_rel);
	std::optional<uint64_t> start;
	for (;;) {
		if (stopping != nullptr && stopping()) return std::nullopt;
		// Reuse native event consumption, timers, one-shot/reset and closed-owner semantics.
		uint32_t gen = 0;
		uint64_t timer_wait_ns = UINT64_MAX;
		const auto polled = exact ? owner->PollEventsPinned(ev, num, &gen, &timer_wait_ns) : owner->PollEventsPinned(ev, num);
		if (polled && *polled != 0) { *out = *polled; return *polled == KERNEL_ERROR_EBADF ? KERNEL_ERROR_EBADF : OK; }
		const auto now = Common::SteadyNs();
		// Native starts its timer after acquiring the queue; contention is not an observed empty queue.
		if (polled && !start) start = now;
		const auto elapsed = start ? (now - *start) / 1000 : 0;
		if (polled && finite && elapsed >= timeout) { *out = 0; return KERNEL_ERROR_ETIMEDOUT; }
		const auto slice = static_cast<uint32_t>(finite && start && elapsed < timeout ? std::min<uint64_t>(1000, timeout - elapsed) : 1000);
		counted.slept = true;
		// Exact mode: the producer wakes this waiter while it still holds the queue mutex, so a missed TryLock is retried
		// after 20 us instead of 1 ms (a holder that bumps nothing, another poller, is as short).
		if (exact && !polled) {
			pinned_wait.lock_miss.fetch_add(1, std::memory_order_relaxed);
			Common::Thread::SleepMicro(20);
			continue;
		}
		pinned_wait.slices.fetch_add(1, std::memory_order_relaxed);
		if (exact) {
			// Bounded by the timeout, the nearest queue timer and a 10 ms stop slice; the kernel compares the generation.
			uint64_t wait_ns = finite ? (timeout - elapsed) * 1000u : 10000000u;
			wait_ns = std::max<uint64_t>(1000, std::min<uint64_t>({wait_ns, timer_wait_ns, 10000000u}));
			const auto result = SyncOnAddress::HostWaitWord(static_cast<void*>(&owner->wake_gen), gen, sizeof(uint32_t), wait_ns);
			if (result != KERNEL_ERROR_EINVAL) { // woken (or the generation already moved), timed out, EINTR: poll again
				pinned_wait.sleep_ns.fetch_add(Common::SteadyNs() - now, std::memory_order_relaxed);
				if (result == OK) pinned_wait.exact.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
		}
		// No blocking mutex/condvar reacquisition can hide a process stop.
		Common::Thread::SleepMicro(slice);
		pinned_wait.sleep_ns.fetch_add(Common::SteadyNs() - now, std::memory_order_relaxed);
	}
}
#endif

int KYTY_SYSV_ABI KernelWaitEqueue(KernelEqueue eq, KernelEvent* ev, int num, int* out,
                                   const KernelUseconds* timo) {
	PRINT_NAME();

	auto owner = KernelPinEqueue(eq);
	if (!owner) {
		return KERNEL_ERROR_EBADF;
	}

	if (ev == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (num < 1) {
		return KERNEL_ERROR_EINVAL;
	}

	EXIT_NOT_IMPLEMENTED(out == nullptr);

	// Events are gathered into host memory and copied to the guest after the queue mutex is released:
	// a write fault on `ev` under that mutex can wait for the GPU thread while the priority thread
	// (TriggerEvent) waits for the mutex and the GPU thread waits for the priority thread.
	std::vector<KernelEvent> events(static_cast<size_t>(num));
	if (timo == nullptr) {
		*out = owner->WaitForEvents(events.data(), num, 0);
	}

	if (timo != nullptr) {
		if (*timo == 0) {
			*out = owner->GetTriggeredEvents(events.data(), num);
		} else {
			*out = owner->WaitForEvents(events.data(), num, *timo);
		}
	}
	if (*out > 0) {
		std::copy_n(events.begin(), *out, ev);
	}

	if (*out == KERNEL_ERROR_EBADF) {
		return KERNEL_ERROR_EBADF;
	}
	if (*out == 0) {
		LOGF("\tEqueue wait timedout: %s\n", owner->GetName().c_str());
		return KERNEL_ERROR_ETIMEDOUT;
	}

	return OK;
}

static void FdEventResetFunc(KernelEqueueEvent* event) {
	EXIT_IF(event == nullptr);
	event->triggered = false;
}

// Based on Prosperismo (github.com/medfa12/prosperismo-public, 2f0abd4e), keeping the size in data.
// shortcut: the descriptor is reported ready once, at registration (our file I/O is synchronous);
// track real readiness when a title waits on a socket or pipe this way.
static int AddFdEvent(KernelEqueue eq, int fd, size_t size, void* udata, int16_t filter) {
	KernelEqueueEvent event {};
	event.event.ident       = static_cast<uintptr_t>(fd);
	event.event.filter      = filter;
	event.event.flags       = EV_ADD;
	event.event.data        = static_cast<intptr_t>(size);
	event.event.udata       = udata;
	event.filter.reset_func = FdEventResetFunc;
	event.triggered         = true;

	return KernelAddEvent(eq, event);
}

int KYTY_SYSV_ABI KernelAddReadEvent(KernelEqueue eq, int fd, size_t size, void* udata) {
	PRINT_NAME();

	return AddFdEvent(eq, fd, size, udata, KERNEL_EVFILT_READ);
}

int KYTY_SYSV_ABI KernelDeleteReadEvent(KernelEqueue eq, int fd) {
	PRINT_NAME();

	return KernelDeleteEvent(eq, static_cast<uintptr_t>(fd), KERNEL_EVFILT_READ);
}

int KYTY_SYSV_ABI KernelAddWriteEvent(KernelEqueue eq, int fd, size_t size, void* udata) {
	PRINT_NAME();

	return AddFdEvent(eq, fd, size, udata, KERNEL_EVFILT_WRITE);
}

int KYTY_SYSV_ABI KernelDeleteWriteEvent(KernelEqueue eq, int fd) {
	PRINT_NAME();

	return KernelDeleteEvent(eq, static_cast<uintptr_t>(fd), KERNEL_EVFILT_WRITE);
}

int KYTY_SYSV_ABI KernelAddUserEvent(KernelEqueue eq, int id) {
	PRINT_NAME();

	LOGF("\t user event add: eq = 0x%016" PRIx64 ", id = %d\n", static_cast<uint64_t>(eq), id);

	KernelEqueueEvent event {};
	event.event.ident         = static_cast<uintptr_t>(id);
	event.event.filter        = KERNEL_EVFILT_USER;
	event.event.flags         = EV_ADD;
	event.event.fflags        = 0;
	event.event.data          = 0;
	event.event.udata         = nullptr;
	event.filter.trigger_func = UserEventTriggerFunc;
	event.filter.reset_func   = UserEventResetFunc;

	return KernelAddEvent(eq, event);
}

int KYTY_SYSV_ABI KernelAddUserEventEdge(KernelEqueue eq, int id) {
	PRINT_NAME();

	LOGF("\t user event edge add: eq = 0x%016" PRIx64 ", id = %d\n", static_cast<uint64_t>(eq), id);

	KernelEqueueEvent event {};
	event.event.ident         = static_cast<uintptr_t>(id);
	event.event.filter        = KERNEL_EVFILT_USER;
	event.event.flags         = EV_ADD | EV_CLEAR;
	event.event.fflags        = 0;
	event.event.data          = 0;
	event.event.udata         = nullptr;
	event.filter.trigger_func = UserEventTriggerFunc;
	event.filter.reset_func   = UserEventResetFunc;

	return KernelAddEvent(eq, event);
}

int KYTY_SYSV_ABI KernelTriggerUserEvent(KernelEqueue eq, int id, void* udata) {
	PRINT_NAME();

	LOGF("\t user event trigger: eq = 0x%016" PRIx64 ", id = %d, udata = 0x%016" PRIx64 "\n",
	     static_cast<uint64_t>(eq), id, reinterpret_cast<uint64_t>(udata));

	return KernelTriggerEvent(eq, static_cast<uintptr_t>(id), KERNEL_EVFILT_USER, udata);
}

int KYTY_SYSV_ABI KernelTriggerUserEventForAll(int id, void* udata) {
	int                          triggered = 0;
	std::vector<KernelEqueueRef> queues;

	{
		Common::LockGuard lock(g_equeues_mutex);
		queues.reserve(g_equeues.size());
		for (const auto& [handle, queue]: g_equeues) {
			queues.push_back(queue);
		}
	}
	for (const auto& eq: queues) {
		if (eq->TriggerEvent(static_cast<uintptr_t>(id), KERNEL_EVFILT_USER, udata) == OK) {
			triggered++;
		}
	}

	return (triggered > 0 ? OK : KERNEL_ERROR_ENOENT);
}

int KYTY_SYSV_ABI KernelDeleteUserEvent(KernelEqueue eq, int id) {
	PRINT_NAME();

	LOGF("\t user event delete: eq = 0x%016" PRIx64 ", id = %d\n", static_cast<uint64_t>(eq), id);

	return KernelDeleteEvent(eq, static_cast<uintptr_t>(id), KERNEL_EVFILT_USER);
}

static int AddTimerEvent(KernelEqueue eq, int id, uint64_t delay_ns, bool periodic, void* udata) {
	const auto now_ns = Common::SteadyNs();
	KernelEqueueEvent event {};
	event.deadline_ns  = delay_ns <= UINT64_MAX - now_ns ? now_ns + delay_ns : UINT64_MAX;
	event.interval_ns  = periodic ? delay_ns : 0;
	event.event.ident  = static_cast<uintptr_t>(id);
	event.event.filter = periodic ? KERNEL_EVFILT_TIMER : KERNEL_EVFILT_HRTIMER;
	event.event.flags  = EV_ADD | (periodic ? EV_CLEAR : EV_ONESHOT);
	event.event.udata  = udata;
	return KernelAddEvent(eq, event);
}

int KYTY_SYSV_ABI KernelAddTimerEvent(KernelEqueue eq, int id, KernelUseconds usec, void* udata) {
	return AddTimerEvent(eq, id, static_cast<uint64_t>(usec) * 1000, true, udata);
}

int KYTY_SYSV_ABI KernelDeleteTimerEvent(KernelEqueue eq, int id) {
	return KernelDeleteEvent(eq, static_cast<uintptr_t>(id), KERNEL_EVFILT_TIMER);
}

int KYTY_SYSV_ABI KernelAddHRTimerEvent(KernelEqueue eq, int id, const KernelTimespec* ts,
                                        void* udata) {
	if (ts == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000ll ||
	    static_cast<uint64_t>(ts->tv_sec) >
	        (UINT64_MAX - static_cast<uint64_t>(ts->tv_nsec)) / 1000000000ull) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto delay_ns =
	    static_cast<uint64_t>(ts->tv_sec) * 1000000000ull + static_cast<uint64_t>(ts->tv_nsec);
	return AddTimerEvent(eq, id, delay_ns, false, udata);
}

int KYTY_SYSV_ABI KernelDeleteHRTimerEvent(KernelEqueue eq, int id) {
	return KernelDeleteEvent(eq, static_cast<uintptr_t>(id), KERNEL_EVFILT_HRTIMER);
}

int KYTY_SYSV_ABI KernelAddAmprEvent(KernelEqueue eq, int id, void* udata) {
	PRINT_NAME();

	LOGF("\t AMPR event add: eq = 0x%016" PRIx64 ", id = %d, udata = 0x%016" PRIx64 "\n",
	     static_cast<uint64_t>(eq), id, reinterpret_cast<uint64_t>(udata));

	if (eq != KERNEL_EQUEUE_INVALID) {
		KernelEqueueEvent event {};
		event.event.ident         = static_cast<uintptr_t>(id);
		event.event.filter        = KERNEL_EVFILT_AMPR;
		event.event.flags         = EV_ADD | EV_CLEAR;
		event.event.fflags        = 0;
		event.event.data          = 0;
		event.event.udata         = udata;
		event.filter.trigger_func = AmprEventTriggerFunc;
		event.filter.reset_func   = UserEventResetFunc;
		(void)KernelAddEvent(eq, event);
	}

	return OK;
}

int KYTY_SYSV_ABI KernelAddAmprSystemEvent(KernelEqueue eq, int id, void* udata) {
	PRINT_NAME();

	LOGF("\t AMPR system event add: eq = 0x%016" PRIx64 ", id = %d, udata = 0x%016" PRIx64 "\n",
	     static_cast<uint64_t>(eq), id, reinterpret_cast<uint64_t>(udata));

	return KernelAddAmprEvent(eq, id, udata);
}

int KYTY_SYSV_ABI KernelDeleteAmprEvent(KernelEqueue eq, int id) {
	PRINT_NAME();

	LOGF("\t AMPR event delete: eq = 0x%016" PRIx64 ", id = %d\n", static_cast<uint64_t>(eq), id);

	if (eq != KERNEL_EQUEUE_INVALID) {
		(void)KernelDeleteEvent(eq, static_cast<uintptr_t>(id), KERNEL_EVFILT_AMPR);
	}

	return OK;
}

int KYTY_SYSV_ABI KernelDeleteAmprSystemEvent(KernelEqueue eq, int id) {
	PRINT_NAME();

	LOGF("\t AMPR system event delete: eq = 0x%016" PRIx64 ", id = %d\n", static_cast<uint64_t>(eq),
	     id);

	return KernelDeleteAmprEvent(eq, id);
}

intptr_t KYTY_SYSV_ABI KernelGetEventData(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr) {
		return ev->data;
	}

	return 0;
}

intptr_t KYTY_SYSV_ABI KernelGetEventFflags(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr) {
		return ev->fflags;
	}

	return 0;
}

int KYTY_SYSV_ABI KernelGetEventFilter(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr) {
		return ev->filter;
	}

	return 0;
}

uintptr_t KYTY_SYSV_ABI KernelGetEventId(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr) {
		return ev->ident;
	}

	return 0;
}

void* KYTY_SYSV_ABI KernelGetEventUserData(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr) {
		return ev->udata;
	}

	return nullptr;
}

int KYTY_SYSV_ABI KernelGetEventError(const KernelEvent* ev) {
	PRINT_NAME();

	if (ev != nullptr && (ev->flags & EV_ERROR) != 0) {
		return static_cast<int>(ev->data);
	}

	return 0;
}

} // namespace Libs::LibKernel::EventQueue
