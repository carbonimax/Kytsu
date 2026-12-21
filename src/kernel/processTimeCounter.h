// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>
#include <mutex>
namespace Libs::LibKernel::ProcessTimeCounter {
inline constexpr uint64_t Frequency = 1000000000;
using Clock = int (*)(clockid_t, timespec*);
struct State {
 std::mutex mutex;
 std::atomic<bool> initialized{false};
 uint64_t origin = 0; // written once, under the mutex, before initialized is published
 std::atomic<uint64_t> last{0}; // only raised (CAS-max) on every path, so locked and lock-free readers share one rule
 static const char* Ticks(uint64_t* ticks, Clock clock) {
  timespec now {};
  if(clock(CLOCK_MONOTONIC,&now)!=0) return "CLOCK_GETTIME_FAILED";
  if(now.tv_sec<0 || now.tv_nsec<0 || now.tv_nsec>=long(Frequency) || uint64_t(now.tv_sec)>(UINT64_MAX-uint64_t(now.tv_nsec))/Frequency) return "CLOCK_VALUE_INVALID";
  *ticks=uint64_t(now.tv_sec)*Frequency+uint64_t(now.tv_nsec);
  return nullptr;
 }
 // The host monotonic clock was seen stepping back: the guest reading stays monotonic (never below the last one given).
 uint64_t Raise(uint64_t ticks) {
  uint64_t seen=last.load(std::memory_order_acquire);
  while(seen<ticks && !last.compare_exchange_weak(seen,ticks,std::memory_order_acq_rel,std::memory_order_acquire)) {}
  return seen<ticks ? ticks : seen;
 }
 const char* Read(uint64_t* result, Clock clock = ::clock_gettime) {
  std::lock_guard lock(mutex);
  uint64_t ticks=0;
  if(const char* error=Ticks(&ticks,clock)) return error;
  if(!initialized.load(std::memory_order_relaxed)) { origin=ticks; initialized.store(true,std::memory_order_release); }
  *result=Raise(ticks)-origin;
  return nullptr;
 }
 // No mutex and no allocation. Before the first locked read publishes the origin it refuses, and the
 // caller takes the locked path.
 const char* ReadLockFree(uint64_t* result, Clock clock = ::clock_gettime) {
  if(!initialized.load(std::memory_order_acquire)) return "CLOCK_UNINITIALIZED";
  uint64_t ticks=0;
  if(const char* error=Ticks(&ticks,clock)) return error;
  *result=Raise(ticks)-origin;
  return nullptr;
 }
};
uint64_t Initial();
const char* TryRead(uint64_t* result);
const char* TryReadLockFree(uint64_t* result);
// Test injection is installed before concurrent use; it never resets the process origin.
void SetClockForTest(Clock clock);
}
