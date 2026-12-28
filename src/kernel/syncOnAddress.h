#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_SYNC_ON_ADDRESS_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_SYNC_ON_ADDRESS_H_

#include "common/abi.h"
#include "common/common.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>

namespace Libs::LibKernel::SyncOnAddress {

using signal_poll_func_t = void (*)();

int Wait32(volatile uint32_t* address, uint32_t expected, const uint32_t* timeout_micros,
           signal_poll_func_t signal_poll = nullptr);
int Wait64(volatile uint64_t* address, uint64_t expected, const uint32_t* timeout_micros,
           signal_poll_func_t signal_poll = nullptr);
int Wait32(volatile uint32_t* address, uint32_t expected, std::chrono::nanoseconds timeout,
           signal_poll_func_t signal_poll = nullptr);
int Wait64(volatile uint64_t* address, uint64_t expected, std::chrono::nanoseconds timeout,
           signal_poll_func_t signal_poll = nullptr);
int Wake(volatile void* address, int32_t count);

#if defined(KYTY_FEX_GUEST)
// The loader holds E exclusively. Arming publishes the flag only after draining all entry locks.
bool PauseGuestWaitWordPolls(std::chrono::steady_clock::time_point until);
void ResumeGuestWaitWordPolls();
// An empty word reports an invalid mapping.
using guest_word_reader_t = void (*)(void*, std::optional<uint64_t>&);
// The registration callback runs under the entry lock and may release E. Reacquire E after return.
// replaced (fast waits): set once the word's mapping is replaced; a WAKE then grants another waiter of the same address.
int WaitGuest64(uint64_t guest, uint64_t expected, std::optional<std::chrono::nanoseconds> timeout, bool (*registered)(void*), guest_word_reader_t read, void* context, bool (*interrupt_pending)(), const std::atomic<bool>* replaced = nullptr);
int WakeGuest(uint64_t guest, int32_t count);
// Signals every WaitGuest64 waiter parked on guest without granting a wake: each rechecks its word and interrupt_pending,
// then waits again. Takes the registry lock, releases it, then takes the entry lock; call it holding neither.
void InterruptGuestWaiters(uint64_t guest);
// Fast waits: notifies every WaitGuest64 waiter without a grant, so each rereads its word (a stop). Call it holding no wait lock.
void InterruptAllGuestWaiters();
// Host compare-and-wait on a process-private word of size 4 or 8 (os_sync_wait_on_address, macOS 14.4). timeout_ns 0
// waits without bound. OK: woken, or the word already differs. Else KERNEL_ERROR_ETIMEDOUT, KERNEL_ERROR_EINTR (signal,
// spurious or ENOMEM: reread and wait again), KERNEL_ERROR_EFAULT (word unreadable) or KERNEL_ERROR_EINVAL (unavailable).
int HostWaitWord(void* address, uint64_t expected, size_t size, uint64_t timeout_ns);
// Wakes one (all=false) or every sleeper of HostWaitWord on address, with the same size. False: none woken or unavailable.
bool HostWakeWord(void* address, size_t size, bool all);
// Thread model bit 4: from then on, WakeGuest and InterruptGuestWaiters also wake WaitGuestDirect64 sleepers.
void SetGuestDirectWaits(bool on);
// HostWaitWord on the host word of an aligned guest uint64 (no registry, no entry lock, no poll). Same results.
int WaitGuestDirect64(uint64_t guest, uint64_t expected, uint64_t timeout_ns);
#endif

} // namespace Libs::LibKernel::SyncOnAddress

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_SYNC_ON_ADDRESS_H_ */
