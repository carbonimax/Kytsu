// SPDX-License-Identifier: GPL-2.0-only
// E with one reader counter per thread: Thread model bit 2 (any value 0-15 with bit 2 set; any other value, or
// none, keeps the unchanged libc++ shared_timed_mutex). Read here, once, when E is constructed (static initialization, before any
// guest thread): thread_model_config is initialized later in this unit.
// Off (libc++): every shared take and every release locks the one internal mutex of E, shared by all guest threads, so
// 1.76 M takes per 5 s convoy on it (__psynch_mutexwait in the profiles).
// On: a shared take is one atomic add on this thread's own counter (its own 128-byte line), then one load of the writer
// word; a release is one atomic subtract, then one load. A writer (Create, a rendezvous, the neutral CP) takes the writer
// mutex (writers stay serialized and timed), raises the writer word, then waits until the counters sum to zero: a reader
// that releases while the word is raised bumps the drain word and wakes it (os_sync_wake_by_address_all), and the writer
// also rechecks every millisecond. A reader that finds the word raised withdraws its count and sleeps on the writer word
// until the writer lowers it (os_sync_wait_on_address), so the writer is preferred as with libc++ (no new reader once a
// writer waits). Same interface and the same timed semantics as shared_timed_mutex, so every caller, the lock order, the
// stall diagnostics (try_lock_shared_for) and the rendezvous are unchanged.
// Order: the reader (add its count; load the writer word) and the writer (store the word; load the counts) are all
// seq_cst, so either the reader sees the writer or the writer sees the count. The guest threads' hardware TSO does not
// order a store before a later load; the explicit seq_cst does. The counters are summed, so a count taken on one thread
// and returned on another would still balance (none is known: every shared hold is released by the thread that took it).
// What it removes: the contention between readers (measured: 1.06 us per take or release, 28.7 ms per frame summed over
// threads). It does not remove a reader's wait behind a writer (the epoch wait), which belongs to the writers.
// Counted (slow paths only, never per take): PERF thread_model e_slots=.
struct EpochSlotStats {
 std::atomic<uint64_t> reader_waits{0},reader_wait_ns{0},writers{0},drain_ns{0},try_refused{0};
};
EpochSlotStats epoch_slot_stats;
// The thread model as a bit set: 3, or 67 with KYTY_ARM_THREAD_MODEL=67. 1 = entry service, 2 = E reader slots (here), 4 = direct umtx waits, 8 = the neutral CP authority as a reader of E
// (GpuCodeAuthority), 16 = host waits (timed umtx waits before E, exact equeue wakes; threadModel.inc.h),
// 32 = reader counts on the child registry for the read-only bridge holds (registryReaders.inc.h), 64 = exact equeue wakes alone.
// Only these two values: the fast umtx waits (syncOnAddress.cpp) do not wake the direct sleepers of bits 4 and 16.
inline unsigned ThreadModelBits() {
 static const unsigned bits=[] { const char* value=std::getenv("KYTY_ARM_THREAD_MODEL"); return value!=nullptr && std::strcmp(value,"67")==0 ? 67u : 3u; }();
 return bits;
}
// E writer census (on with any thread model bit): every exclusive episode of E
// by class, plus the bit 8 reader authorities, in PERF thread_model e_writers=class:episodes:refused:acquire_ms:hold_ms.
// acquire times each attempt (writer drain, rendezvous acks), refused or not; hold runs from a successful acquire to its
// release. Two clock reads per episode, never per HLE entry. Classes: cp_auth = a data GpuCodeAuthority on a host
// thread (what bit 8 serves as a reader), vm_auth = the same on a guest thread or marked AuthorityStopWorld (VM or
// alias changes, even when the CP runs them), neutral = another
// neutral rendezvous (SetFlip, AvPlayer), rendezvous = a full rendezvous (loader, fibers, teardown), create = Create's
// exclusive E, cp_reader = a bit 8 authority (E shared, no rendezvous).
enum : unsigned { CensusWriterCpAuth, CensusWriterVmAuth, CensusWriterNeutral, CensusWriterRendezvous, CensusWriterCreate, CensusWriterCpReader, CensusWriterKinds };
constexpr const char* kCensusWriterNames[CensusWriterKinds]={"cp_auth","vm_auth","neutral","rendezvous","create","cp_reader"};
struct EpochWriterCensus {
 const bool on=[] {
  return ThreadModelBits()!=0;
 }();
 std::array<std::atomic<uint64_t>,CensusWriterKinds> n{},refused{},acquire_ns{},hold_ns{};
 int64_t Now() const { return on ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() : 0; }
 // Returns the hold start (0 when off or refused).
 int64_t Attempted(unsigned kind,int64_t start,bool ok) {
  if(!start) return 0;
  const auto now=Now();
  (ok ? n : refused)[kind].fetch_add(1,std::memory_order_relaxed);
  acquire_ns[kind].fetch_add(uint64_t(std::max<int64_t>(0,now-start)),std::memory_order_relaxed);
  return ok ? now : 0;
 }
 void Released(unsigned kind,int64_t since) { if(since) hold_ns[kind].fetch_add(uint64_t(std::max<int64_t>(0,Now()-since)),std::memory_order_relaxed); }
};
EpochWriterCensus epoch_writer_census;
class EpochLock {
public:
 using Clock=std::chrono::steady_clock;
 const bool slots=(ThreadModelBits()&2)!=0;
 void lock() { if(!slots) { legacy.lock(); return; } (void)ExclusiveUntil(Clock::time_point::max()); }
 bool try_lock() {
  if(!slots) return legacy.try_lock();
  // A refused try (the neutral CP retries it) must not stall the readers: look before raising the word.
  if(!ReadersIdle() || !writers.try_lock()) { epoch_slot_stats.try_refused.fetch_add(1,std::memory_order_relaxed); return false; }
  writer.store(1,std::memory_order_seq_cst);
  if(ReadersIdle()) return true;
  Lower();
  epoch_slot_stats.try_refused.fetch_add(1,std::memory_order_relaxed);
  return false;
 }
 bool try_lock_until(Clock::time_point until) { return slots ? ExclusiveUntil(until) : legacy.try_lock_until(until); }
 void unlock() { if(!slots) { legacy.unlock(); return; } Lower(); }
 void lock_shared() { if(!slots) { legacy.lock_shared(); return; } (void)SharedUntil(Clock::time_point::max()); }
 bool try_lock_shared() { return slots ? TryShared() : legacy.try_lock_shared(); }
 template<class Rep,class Period> bool try_lock_shared_for(const std::chrono::duration<Rep,Period>& wait) {
  if(!slots) return legacy.try_lock_shared_for(wait);
  return SharedUntil(Clock::now()+std::chrono::duration_cast<Clock::duration>(wait));
 }
 void unlock_shared() { if(!slots) { legacy.unlock_shared(); return; } Release(Own()); }
private:
 static constexpr unsigned kSlots=256;
 struct alignas(128) Slot { std::atomic<int64_t> count{0}; };
 std::shared_timed_mutex legacy;
 std::timed_mutex writers;
 alignas(128) std::atomic<uint32_t> writer{0};
 alignas(128) std::atomic<uint32_t> drain{0};
 std::atomic<unsigned> next_slot{0};
 std::array<Slot,kSlots> counts{};
 static int64_t NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
 // The single E object: a thread keeps its first slot (256 slots; more threads share a counter, still exact).
 std::atomic<int64_t>& Own() {
  thread_local const unsigned index=next_slot.fetch_add(1,std::memory_order_relaxed)%kSlots;
  return counts[index].count;
 }
 bool ReadersIdle() const {
  int64_t sum=0;
  for(const auto& slot:counts) sum+=slot.count.load(std::memory_order_seq_cst);
  return sum==0;
 }
 static uint64_t SliceNs(Clock::time_point now,Clock::time_point until,std::chrono::nanoseconds cap) {
  const auto left=until==Clock::time_point::max() ? cap : std::min<Clock::duration>(cap,until-now);
  return uint64_t(std::max<int64_t>(1,std::chrono::duration_cast<std::chrono::nanoseconds>(left).count()));
 }
 bool TryShared() {
  auto& own=Own();
  own.fetch_add(1,std::memory_order_seq_cst);
  if(writer.load(std::memory_order_seq_cst)==0) return true;
  Release(own);
  return false;
 }
 void Release(std::atomic<int64_t>& own) {
  own.fetch_sub(1,std::memory_order_seq_cst);
  if(writer.load(std::memory_order_seq_cst)==0) return;
  drain.fetch_add(1,std::memory_order_seq_cst);
  (void)Libs::LibKernel::SyncOnAddress::HostWakeWord(&drain,sizeof(uint32_t),true);
 }
 bool SharedUntil(Clock::time_point until) {
  int64_t start=0;
  for(;;) {
   if(TryShared()) break;
   if(!start) start=NowNs();
   const uint32_t seen=writer.load(std::memory_order_seq_cst);
   if(!seen) continue;
   const auto now=Clock::now();
   if(now>=until) { epoch_slot_stats.reader_waits.fetch_add(1,std::memory_order_relaxed); epoch_slot_stats.reader_wait_ns.fetch_add(uint64_t(NowNs()-start),std::memory_order_relaxed); return false; }
   // Lowering the word changes it, so a sleeper cannot miss it; the 100 ms cap only bounds an unavailable os_sync.
   if(Libs::LibKernel::SyncOnAddress::HostWaitWord(&writer,seen,sizeof(uint32_t),SliceNs(now,until,std::chrono::milliseconds(100)))==Libs::LibKernel::KERNEL_ERROR_EINVAL) std::this_thread::yield();
  }
  if(start) { epoch_slot_stats.reader_waits.fetch_add(1,std::memory_order_relaxed); epoch_slot_stats.reader_wait_ns.fetch_add(uint64_t(NowNs()-start),std::memory_order_relaxed); }
  return true;
 }
 bool ExclusiveUntil(Clock::time_point until) {
  if(until==Clock::time_point::max()) writers.lock();
  else if(!writers.try_lock_until(until)) return false;
  writer.store(1,std::memory_order_seq_cst);
  const int64_t start=NowNs();
  for(;;) {
   // The drain value is read before the counts: a release after the scan bumps it, so the wait below returns.
   const uint32_t seen=drain.load(std::memory_order_seq_cst);
   if(ReadersIdle()) break;
   const auto now=Clock::now();
   if(now>=until) { Lower(); return false; }
   if(Libs::LibKernel::SyncOnAddress::HostWaitWord(&drain,seen,sizeof(uint32_t),SliceNs(now,until,std::chrono::milliseconds(1)))==Libs::LibKernel::KERNEL_ERROR_EINVAL) std::this_thread::yield();
  }
  epoch_slot_stats.writers.fetch_add(1,std::memory_order_relaxed);
  epoch_slot_stats.drain_ns.fetch_add(uint64_t(NowNs()-start),std::memory_order_relaxed);
  return true;
 }
 void Lower() {
  writer.store(0,std::memory_order_seq_cst);
  (void)Libs::LibKernel::SyncOnAddress::HostWakeWord(&writer,sizeof(uint32_t),true);
  writers.unlock();
 }
};
