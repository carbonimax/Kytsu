#include "kernel/syncOnAddress.h"

#include "common/threads.h"
#include "libs/errno.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#if defined(KYTY_FEX_GUEST)
#include "common/guestMemory.h"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#if defined(__APPLE__)
#include <os/os_sync_wait_on_address.h>
#endif
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
#include <cerrno>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Libs::LibKernel::SyncOnAddress {

namespace {

constexpr uint32_t SIGNAL_POLL_MICROS = 10000;

using Clock = std::chrono::steady_clock;

#if defined(KYTY_FEX_GUEST)
std::atomic<bool> guest_wait_word_polls_paused{false};
std::atomic<uint32_t> portable_waiters {0}; // the other waits (Wait32, Wait64), which WakeGuest serves too
// Thread model bit 4 (SetGuestDirectWaits): WakeGuest and InterruptGuestWaiters also wake the guest threads
// sleeping in WaitGuestDirect64 on the host word itself.
std::atomic<bool> guest_direct_waits{false};
#endif

template <typename T>
[[nodiscard]] bool IsValidWaitAddress(const volatile T* address) {
	return address != nullptr && (reinterpret_cast<uintptr_t>(address) & (alignof(T) - 1u)) == 0;
}

[[nodiscard]] bool IsValidWakeAddress(const volatile void* address) {
	return address != nullptr &&
	       (reinterpret_cast<uintptr_t>(address) & (alignof(uint32_t) - 1u)) == 0;
}

template <typename T>
[[nodiscard]] T ReadWord(const volatile T* address) {
	return __atomic_load_n(address, __ATOMIC_ACQUIRE);
}

struct WaitDeadline {
	bool              finite = false;
	Clock::time_point end {};
};

[[nodiscard]] WaitDeadline MakeDeadline(std::chrono::nanoseconds timeout) {
	const auto now = Clock::now();
	const auto remaining = Clock::time_point::max() - now;
	return {true, timeout >= remaining ? Clock::time_point::max() : now + timeout};
}

[[nodiscard]] WaitDeadline MakeDeadline(const uint32_t* timeout_micros) {
	if (timeout_micros == nullptr) {
		return {};
	}
	return MakeDeadline(std::chrono::microseconds(*timeout_micros));
}

[[nodiscard]] uint32_t GetWaitSliceMicros(const WaitDeadline& deadline, bool first_wait) {
	if (!deadline.finite) {
		return SIGNAL_POLL_MICROS;
	}

	const auto now = Clock::now();
	if (now >= deadline.end) {
		return first_wait ? 0u : UINT32_MAX;
	}

	const auto remaining =
	    std::chrono::ceil<std::chrono::microseconds>(deadline.end - now).count();
	return static_cast<uint32_t>(std::min<int64_t>(remaining, SIGNAL_POLL_MICROS));
}

void PollSignals(signal_poll_func_t signal_poll) {
	if (signal_poll != nullptr) {
		signal_poll();
	}
}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)

template <typename T>
int WaitLinux(volatile T* address, T expected, const WaitDeadline& deadline,
              signal_poll_func_t signal_poll) {
	bool       first_wait = true;

	for (;;) {
		if (ReadWord(address) != expected) {
			return OK;
		}
		const auto slice_micros = GetWaitSliceMicros(deadline, first_wait);
		if (slice_micros == UINT32_MAX) {
			return ReadWord(address) == expected ? KERNEL_ERROR_ETIMEDOUT : OK;
		}
		const timespec timeout = {
		    .tv_sec  = static_cast<time_t>(slice_micros / 1000000u),
		    .tv_nsec = static_cast<long>(slice_micros % 1000000u) * 1000L,
		};

		long result     = 0;
		int  wait_error = 0;
		result          = syscall(SYS_futex, const_cast<T*>(address), FUTEX_WAIT_PRIVATE,
		                          static_cast<uint32_t>(expected), &timeout, nullptr, 0);
		if (result != 0) {
			wait_error = errno;
		}
		if (result == 0 || wait_error == EAGAIN) {
			return OK;
		}
		// EFAULT: the GPU took the page since the load above, and the next load opens it again.
		if (wait_error != ETIMEDOUT && wait_error != EINTR && wait_error != EFAULT) {
			return KERNEL_ERROR_EINVAL;
		}

		PollSignals(signal_poll);
		if (deadline.finite && Clock::now() >= deadline.end) {
			return ReadWord(address) == expected ? KERNEL_ERROR_ETIMEDOUT : OK;
		}
		first_wait = false;
	}
}

int WakeLinux(volatile void* address, int32_t count) {
	// The legacy FUTEX_WAKE path may wake one waiter when count is zero.
	if (count == 0) {
		return OK;
	}

	const auto result = syscall(SYS_futex, const_cast<void*>(address), FUTEX_WAKE_PRIVATE, count,
	                            nullptr, nullptr, 0);
	return result < 0 ? KERNEL_ERROR_EINVAL : OK;
}

#endif

struct PortableWaiter {
	Common::CondVar condition;
	bool            wake_requested = false;
};

struct PortableAddressEntry {
	Common::Mutex              mutex;
	std::list<PortableWaiter*> waiters;
};

struct PortableAddressRegistry {
	std::mutex                                                           mutex;
	std::unordered_map<uintptr_t, std::shared_ptr<PortableAddressEntry>> entries;
};

PortableAddressRegistry& GetPortableRegistry() {
	static PortableAddressRegistry registry;
	return registry;
}

std::shared_ptr<PortableAddressEntry> RegisterPortableWaiter(volatile void*  address,
                                                             PortableWaiter* waiter) {
	auto&           registry = GetPortableRegistry();
	std::lock_guard registry_lock(registry.mutex);
	auto&           entry = registry.entries[reinterpret_cast<uintptr_t>(address)];
	if (!entry) {
		entry = std::make_shared<PortableAddressEntry>();
	}
	entry->mutex.Lock();
	entry->waiters.push_back(waiter);
	return entry;
}

void UnregisterPortableWaiter(volatile void*                               address,
                              const std::shared_ptr<PortableAddressEntry>& entry,
                              PortableWaiter*                              waiter) {
	entry->waiters.remove(waiter);
	const bool empty = entry->waiters.empty();
	entry->mutex.Unlock();
	if (!empty) {
		return;
	}

	auto&           registry = GetPortableRegistry();
	std::lock_guard registry_lock(registry.mutex);
	entry->mutex.Lock();
	const auto it = registry.entries.find(reinterpret_cast<uintptr_t>(address));
	if (it != registry.entries.end() && it->second == entry && entry->waiters.empty()) {
		registry.entries.erase(it);
	}
	entry->mutex.Unlock();
}

template <typename T, typename Read>
int WaitPortable(volatile void* address, T expected, const WaitDeadline& deadline,
                 signal_poll_func_t signal_poll, Read read) {
#if defined(KYTY_FEX_GUEST)
	struct Counted {
		Counted() { portable_waiters.fetch_add(1, std::memory_order_seq_cst); }
		~Counted() { portable_waiters.fetch_sub(1, std::memory_order_seq_cst); }
	} counted;
#endif
	PortableWaiter waiter;
	auto entry = RegisterPortableWaiter(address, &waiter);
	bool first_wait = true;
	int result = OK;

	for (;;) {
		const auto word = read();
		if (!word) { result = KERNEL_ERROR_EFAULT; break; }
		if (*word != expected || waiter.wake_requested) break;
		const auto slice_micros = GetWaitSliceMicros(deadline, first_wait);
		if (slice_micros == UINT32_MAX || slice_micros == 0) { result = KERNEL_ERROR_ETIMEDOUT; break; }

		(void)waiter.condition.WaitFor(&entry->mutex, slice_micros);
		entry->mutex.Unlock();
		PollSignals(signal_poll);
		entry->mutex.Lock();
		first_wait = false;
	}

	UnregisterPortableWaiter(address, entry, &waiter);
	return result;
}

int WakePortable(volatile void* address, int32_t count, int32_t* woken = nullptr) {
	if (count == 0) {
		return OK;
	}
	auto&            registry = GetPortableRegistry();
	std::unique_lock registry_lock(registry.mutex);
	const auto       it = registry.entries.find(reinterpret_cast<uintptr_t>(address));
	if (it == registry.entries.end()) {
		return OK;
	}
	auto entry = it->second;
	entry->mutex.Lock();
	registry_lock.unlock();

	int32_t remaining = count;
	for (auto* waiter: entry->waiters) {
		if (!waiter->wake_requested) {
			waiter->wake_requested = true;
			waiter->condition.Signal();
			if (woken != nullptr) {
				++*woken;
			}
			if (remaining != INT_MAX && --remaining == 0) {
				break;
			}
		}
	}
	entry->mutex.Unlock();
	return OK;
}

template <typename T>
int WaitImpl(volatile T* address, T expected, const WaitDeadline& deadline,
             signal_poll_func_t signal_poll) {
	if (!IsValidWaitAddress(address)) {
		return KERNEL_ERROR_EINVAL;
	}

	int result = OK;
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	result = WaitLinux(address, expected, deadline, signal_poll);
#else
	result = WaitPortable(address, expected, deadline, signal_poll, [address]() -> std::optional<T> { return ReadWord(address); });
#endif
	PollSignals(signal_poll);
	return result;
}

#if defined(KYTY_FEX_GUEST)
// KYTY_ARM_UMTX_FAST=1 (off by default): the same registration and grant rules as the portable waiters (a WAKE grants up to
// count registered waiters under the lock, a grant is never lost and wins over interruption and timeout), at a lower cost:
// one lock per address shard, no allocation, the guest word read outside the lock, and each waiter asleep on its own word.
bool FastWaits() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_ARM_UMTX_FAST");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return on;
}

struct FastWaiter {
	uint64_t                 guest    = 0;
	const std::atomic<bool>* replaced = nullptr; // the word's replacement witness, null when the caller has none
	std::atomic<uint32_t>    state {0};          // bit 0: granted; +2 per notification without grant. Written under the shard lock.
	FastWaiter*              prev = nullptr;
	FastWaiter*              next = nullptr;
};

struct alignas(128) FastShard {
	std::mutex            mutex;
	FastWaiter*           head = nullptr;
	FastWaiter*           tail = nullptr;
	std::atomic<uint32_t> reads {0}; // guest word reads in flight, drained by PauseGuestWaitWordPolls
};
FastShard fast_shards[64];

FastShard& ShardOf(uint64_t guest) {
	return fast_shards[((guest >> 2) * 0x9E3779B97F4A7C15ull) >> 58];
}

// Under the shard lock: a waiter unlinks under it too, so its state is alive for the host wake.
void Notify(FastWaiter* waiter, uint32_t add) {
	waiter->state.fetch_add(add, std::memory_order_release);
	(void)HostWakeWord(&waiter->state, sizeof(uint32_t), true);
}

int32_t WakeFast(uint64_t guest, int32_t count) {
	if (count == 0) {
		return 0;
	}
	auto&           shard = ShardOf(guest);
	std::lock_guard lock(shard.mutex);
	int32_t         woken = 0;
	for (auto* waiter = shard.head; waiter != nullptr && woken < count; waiter = waiter->next) {
		if (waiter->guest != guest || (waiter->state.load(std::memory_order_relaxed) & 1u) != 0) {
			continue;
		}
		// Its word was replaced since it was read: the grant goes to a waiter of the current object, this one rereads (EFAULT).
		if (waiter->replaced != nullptr && waiter->replaced->load(std::memory_order_acquire)) {
			Notify(waiter, 2);
			continue;
		}
		Notify(waiter, 1);
		++woken;
	}
	return woken;
}

// guest 0 (never a waited word): every waiter of the shard.
void InterruptShard(FastShard& shard, uint64_t guest) {
	std::lock_guard lock(shard.mutex);
	for (auto* waiter = shard.head; waiter != nullptr; waiter = waiter->next) {
		if (guest == 0 || waiter->guest == guest) {
			Notify(waiter, 2);
		}
	}
}

int WaitFast(uint64_t guest, uint64_t expected, const WaitDeadline& deadline, bool (*registered)(void*), guest_word_reader_t read, void* context, bool (*interrupt_pending)(), const std::atomic<bool>* replaced) {
	constexpr uint64_t SliceNs = 100000000; // bounds a word changed without a WAKE
	FastWaiter         waiter;
	waiter.guest    = guest;
	waiter.replaced = replaced;
	auto& shard     = ShardOf(guest);
	// Unlinked by the decision below, or by unwinding: the list never keeps a dead stack entry.
	struct Link {
		FastShard&  shard;
		FastWaiter& waiter;
		bool        linked = true;
		Link(FastShard& s, FastWaiter& w): shard(s), waiter(w) {
			std::lock_guard lock(shard.mutex);
			waiter.prev = shard.tail;
			(shard.tail != nullptr ? shard.tail->next : shard.head) = &waiter;
			shard.tail = &waiter;
		}
		void Unlink() {
			(waiter.prev != nullptr ? waiter.prev->next : shard.head) = waiter.next;
			(waiter.next != nullptr ? waiter.next->prev : shard.tail) = waiter.prev;
			linked = false;
		}
		~Link() {
			if (linked) {
				std::lock_guard lock(shard.mutex);
				Unlink();
			}
		}
	} link(shard, waiter);
	struct Reading {
		std::atomic<uint32_t>& reads;
		~Reading() { reads.fetch_sub(1, std::memory_order_release); }
	};
	int result = OK;
	if (!registered(context)) {
		result = KERNEL_ERROR_ECANCELED;
	}
	while (result == OK) {
		const auto seen = waiter.state.load(std::memory_order_acquire); // before the checks: a later notification changes it
		if ((seen & 1u) != 0) {
			break;
		}
		// Count the read, then look at the pause; the pause is set, then waits for the count (both seq_cst).
		shard.reads.fetch_add(1, std::memory_order_seq_cst);
		bool                    paused = false;
		std::optional<uint64_t> word;
		{
			const Reading reading {shard.reads};
			paused = guest_wait_word_polls_paused.load(std::memory_order_seq_cst);
			if (!paused) {
				read(context, word);
			}
		}
		uint64_t slice = SliceNs;
		if (paused) {
			slice = SIGNAL_POLL_MICROS * uint64_t {1000};
		} else if (!word) {
			result = KERNEL_ERROR_EFAULT;
			break;
		} else if (*word != expected) {
			break;
		} else if (interrupt_pending()) {
			result = KERNEL_ERROR_EINTR;
			break;
		} else if (deadline.finite) {
			const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.end - Clock::now()).count();
			if (left <= 0) {
				result = KERNEL_ERROR_ETIMEDOUT;
				break;
			}
			slice = std::min<uint64_t>(slice, static_cast<uint64_t>(left));
		}
		if (HostWaitWord(&waiter.state, seen, sizeof(uint32_t), slice) == KERNEL_ERROR_EINVAL) {
			std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(slice, 100000))); // no os_sync on this macOS
		}
	}
	bool forward = false;
	{
		std::lock_guard lock(shard.mutex);
		link.Unlink();
		const bool granted = (waiter.state.load(std::memory_order_relaxed) & 1u) != 0;
		if (result == KERNEL_ERROR_ECANCELED) {
			forward = granted; // E was never released: this waiter never waited, its grant goes on
		} else if (granted) {
			result = OK; // a grant given before this decision wins
		} else if (result == KERNEL_ERROR_ETIMEDOUT && interrupt_pending()) {
			result = KERNEL_ERROR_EINTR; // raised before the expiry was decided here
		}
	}
	if (forward) {
		(void)WakeGuest(guest, 1);
	}
	return result;
}
#endif

} // namespace

int Wait32(volatile uint32_t* address, uint32_t expected, const uint32_t* timeout_micros,
           signal_poll_func_t signal_poll) {
	return WaitImpl(address, expected, MakeDeadline(timeout_micros), signal_poll);
}

int Wait64(volatile uint64_t* address, uint64_t expected, const uint32_t* timeout_micros,
           signal_poll_func_t signal_poll) {
	return WaitImpl(address, expected, MakeDeadline(timeout_micros), signal_poll);
}

int Wait32(volatile uint32_t* address, uint32_t expected, std::chrono::nanoseconds timeout,
           signal_poll_func_t signal_poll) {
	return WaitImpl(address, expected, MakeDeadline(timeout), signal_poll);
}

int Wait64(volatile uint64_t* address, uint64_t expected, std::chrono::nanoseconds timeout,
           signal_poll_func_t signal_poll) {
	return WaitImpl(address, expected, MakeDeadline(timeout), signal_poll);
}

int Wake(volatile void* address, int32_t count) {
	if (!IsValidWakeAddress(address) || count < 0) {
		return KERNEL_ERROR_EINVAL;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	return WakeLinux(address, count);
#endif
	return WakePortable(address, count);
}

#if defined(KYTY_FEX_GUEST)
bool PauseGuestWaitWordPolls(Clock::time_point until) {
	if (FastWaits()) {
		guest_wait_word_polls_paused.store(true, std::memory_order_seq_cst);
		for (auto& shard: fast_shards) {
			while (shard.reads.load(std::memory_order_seq_cst) != 0) {
				if (Clock::now() >= until) {
					guest_wait_word_polls_paused.store(false, std::memory_order_release);
					return false;
				}
				std::this_thread::yield();
			}
		}
		if (portable_waiters.load(std::memory_order_seq_cst) == 0 && Clock::now() < until) {
			return true;
		}
	}
	// Fast waits: the flag is already set, so every failed exit clears it.
	const auto fail = [] {
		if (FastWaits()) {
			guest_wait_word_polls_paused.store(false, std::memory_order_release);
		}
		return false;
	};
	auto& registry = GetPortableRegistry();
	std::unique_lock lock(registry.mutex, std::defer_lock);
	while (!lock.try_lock()) {
		if (Clock::now() >= until) return fail();
		std::this_thread::yield();
	}
	// Drain in-flight polls before publishing the flag under all entry locks.
	auto locked_end = registry.entries.begin();
	while (locked_end != registry.entries.end() && Clock::now() < until) {
		if (locked_end->second->mutex.TryLock()) {
			++locked_end;
		} else {
			std::this_thread::yield();
		}
	}
	const bool ready = locked_end == registry.entries.end() && Clock::now() < until;
	if (ready) {
		guest_wait_word_polls_paused.store(true, std::memory_order_release);
	}
	for (auto it = registry.entries.begin(); it != locked_end; ++it) {
		it->second->mutex.Unlock();
	}
	return ready || fail();
}

void ResumeGuestWaitWordPolls() {
	guest_wait_word_polls_paused.store(false, std::memory_order_release);
}

int WaitGuest64(uint64_t guest, uint64_t expected, std::optional<std::chrono::nanoseconds> timeout, bool (*registered)(void*), guest_word_reader_t read, void* context, bool (*interrupt_pending)(), const std::atomic<bool>* replaced) {
	void* const address = reinterpret_cast<void*>(guest);
	const auto deadline = timeout ? MakeDeadline(*timeout) : WaitDeadline {};
	if (FastWaits()) {
		return WaitFast(guest, expected, deadline, registered, read, context, interrupt_pending, replaced);
	}
	PortableWaiter waiter;
	const auto entry = RegisterPortableWaiter(address, &waiter);
	// The bridge can publish its parked origin once WakeGuest can find the waiter.
	if (!registered(context)) {
		UnregisterPortableWaiter(address, entry, &waiter);
		return KERNEL_ERROR_ECANCELED;
	}

	bool first_wait = true;
	int  result     = OK;
	for (;;) {
		// A wake granted under the entry mutex wins over interruption and timeout.
		if (waiter.wake_requested) {
			break;
		}
		if (guest_wait_word_polls_paused.load(std::memory_order_acquire)) {
			(void)waiter.condition.WaitFor(&entry->mutex, SIGNAL_POLL_MICROS);
			continue;
		}
		std::optional<uint64_t> word;
		read(context, word);
		if (!word) {
			result = KERNEL_ERROR_EFAULT;
			break;
		}
		if (*word != expected) {
			break;
		}
		if (interrupt_pending()) {
			result = KERNEL_ERROR_EINTR;
			break;
		}
		const auto slice_micros = GetWaitSliceMicros(deadline, first_wait);
		if (slice_micros == UINT32_MAX || slice_micros == 0) {
			result = KERNEL_ERROR_ETIMEDOUT;
			break;
		}

		(void)waiter.condition.WaitFor(&entry->mutex, slice_micros);
		first_wait = false;
	}

	UnregisterPortableWaiter(address, entry, &waiter);
	return result;
}

int HostWaitWord(void* address, uint64_t expected, size_t size, uint64_t timeout_ns) {
#if defined(__APPLE__)
	if (__builtin_available(macOS 14.4, *)) {
		const int result = timeout_ns == 0
		                       ? os_sync_wait_on_address(address, expected, size, OS_SYNC_WAIT_ON_ADDRESS_NONE)
		                       : os_sync_wait_on_address_with_timeout(address, expected, size, OS_SYNC_WAIT_ON_ADDRESS_NONE,
		                                                              OS_CLOCK_MACH_ABSOLUTE_TIME, timeout_ns);
		if (result >= 0) {
			return OK;
		}
		switch (errno) {
			case ETIMEDOUT: return KERNEL_ERROR_ETIMEDOUT;
			case EINTR:
			case ENOMEM: return KERNEL_ERROR_EINTR; // early return: the caller rereads its condition and waits again
			case EFAULT: return KERNEL_ERROR_EFAULT;
			default: return KERNEL_ERROR_EINVAL;
		}
	}
#endif
	(void)address, (void)expected, (void)size, (void)timeout_ns;
	return KERNEL_ERROR_EINVAL;
}

bool HostWakeWord(void* address, size_t size, bool all) {
#if defined(__APPLE__)
	if (__builtin_available(macOS 14.4, *)) {
		return (all ? os_sync_wake_by_address_all(address, size, OS_SYNC_WAKE_BY_ADDRESS_NONE)
		            : os_sync_wake_by_address_any(address, size, OS_SYNC_WAKE_BY_ADDRESS_NONE)) == 0;
	}
#endif
	(void)address, (void)size, (void)all;
	return false;
}

void SetGuestDirectWaits(bool on) {
	guest_direct_waits.store(on, std::memory_order_release);
}

namespace {
void* GuestDirectWord(uint64_t guest) {
	if (guest == 0 || guest % alignof(uint64_t) != 0 || !Common::GuestMemory::Valid(guest, sizeof(uint64_t))) {
		return nullptr;
	}
	return reinterpret_cast<void*>(Common::GuestMemory::HostAddress(guest, sizeof(uint64_t)));
}

// Up to count direct sleepers on guest (one os_sync wake each, stopped at the first ENOENT); 64 or more wakes them all.
void WakeGuestDirect(uint64_t guest, int32_t count) {
	void* const word = GuestDirectWord(guest);
	if (word == nullptr || count <= 0) {
		return;
	}
	if (count >= 64) {
		(void)HostWakeWord(word, sizeof(uint64_t), true);
		return;
	}
	for (int32_t i = 0; i < count && HostWakeWord(word, sizeof(uint64_t), false); ++i) {
	}
}
} // namespace

int WaitGuestDirect64(uint64_t guest, uint64_t expected, uint64_t timeout_ns) {
	void* const word = GuestDirectWord(guest);
	return word == nullptr ? KERNEL_ERROR_EINVAL : HostWaitWord(word, expected, sizeof(uint64_t), timeout_ns);
}

int WakeGuest(uint64_t guest, int32_t count) {
	if (!guest || guest%alignof(uint32_t) || count<0) return KERNEL_ERROR_EINVAL;
	int32_t woken = 0;
	if (FastWaits()) {
		woken = WakeFast(guest, count);
		if (woken < count && portable_waiters.load(std::memory_order_seq_cst) != 0) {
			(void)WakePortable(reinterpret_cast<void*>(guest), count == INT_MAX ? INT_MAX : count - woken);
		}
		return OK;
	}
	const int result = WakePortable(reinterpret_cast<void*>(guest), count, &woken);
	// Both populations share the count: the portable waiters of the full path first, then the direct sleepers.
	if (guest_direct_waits.load(std::memory_order_acquire) && count > woken) {
		WakeGuestDirect(guest, count == INT_MAX ? INT_MAX : count - woken);
	}
	return result;
}

void InterruptGuestWaiters(uint64_t guest) {
	if (FastWaits()) {
		InterruptShard(ShardOf(guest), guest);
		return;
	}
	// A direct sleeper rechecks its exception bit on any return; a wake before it sleeps is caught by its slice.
	if (guest_direct_waits.load(std::memory_order_acquire)) {
		WakeGuestDirect(guest, INT_MAX);
	}
	auto&            registry = GetPortableRegistry();
	std::unique_lock registry_lock(registry.mutex);
	const auto       it = registry.entries.find(static_cast<uintptr_t>(guest));
	if (it == registry.entries.end()) {
		return;
	}
	// Unlike WakePortable, drop the registry before blocking on the entry: the raiser holds no E, so it must not stall
	// PauseGuestWaitWordPolls. A waiter registering after this lookup already sees the raiser's bit.
	auto entry = it->second;
	registry_lock.unlock();
	entry->mutex.Lock();
	for (auto* waiter: entry->waiters) {
		waiter->condition.Signal();
	}
	entry->mutex.Unlock();
}

void InterruptAllGuestWaiters() {
	if (!FastWaits()) {
		return; // the portable waiters poll every 10 ms
	}
	for (auto& shard: fast_shards) {
		InterruptShard(shard, 0);
	}
}
#endif

} // namespace Libs::LibKernel::SyncOnAddress
