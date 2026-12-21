// SPDX-License-Identifier: GPL-2.0-only
// Thread model bit 32 (default off): the child registry R (child_registry_mutex) gets per-thread reader
// counts for the holds declared read-only (RegistryReadHold: the AGC bridge writes and patch-address bridges, which
// read the inventory and write no registry state). Every other take of R (thread creation and exit, resource
// publication, wait sections, rendezvous, fibers, the CP authorities, every unmarked bridge) stays a writer, unchanged.
// Why: in the AGC bridge R is held across the whole body, including the wait for the memory guard G and the guarded
// write; two or three command-buffer threads queue on R behind each other (measured: 16.6 us per take, about 18 ms of thread
// wait per frame, the owner being another AGC hold in 81 % of the contended samples).
// Protocol (EpochLock's, on R): a reader adds 1 to its own counter (its own 128-byte line), then loads the writer word;
// if raised, it withdraws, bumps the drain word for the writer and sleeps on the writer word. A writer takes the base
// mutex (writers stay serialized, timed and witnessed as before), raises the writer word, then waits until the counters
// sum to zero; a try writer looks first and is refused without raising the word when a reader is in, so a failed try
// never stalls a reader; a timed writer gives up at its deadline (word lowered, base mutex returned). The writer lowers
// the word before returning the base mutex. Reader and writer accesses are seq_cst: hardware TSO lets a store pass a
// later load, the Dekker pair needs the explicit order.
// What stays serialized: the bodies of the marked holds all take G next (FiberMemoryGuard = lock_upgrade, one guard
// at a time), and every write they make under R (AgcGrowthClaim::active, the guest reader caches, GuardTag) happens
// under G. The only new concurrency is the window between the R take and the G take, where a principal thread records
// its stack: a reader records nothing when the recorded value is unchanged, else it leaves its count and takes R as a
// writer before reading anything (counted upgrade, named once).
// Not changed: the lock order E -> R -> G; a thread that takes R while it already holds R as a reader blocks (lock) or is
// refused (try), as with the non-recursive mutex (named once). Readers publish no owner (OwnerGuest, state_guest): the
// rendezvous and IME busy diagnostics and the REGISTRY_BUSY owner match see writers only.
// The check mode (off in this build) with bit 32: R stays the mutex; every marked hold is counted, and when it blocks, whether
// the holder was another marked hold (what the effect removes from R; the queue moves to G) or a writer.
// Mode set once by thread_model_config at static initialization (same prerequisites as the model: bit 1, hle_fastpath_on,
// the build), before any guest thread. PERF thread_registry on stdout every 5 s with PERF thread_model.
#if defined(KYTY_FEX_GUEST)
std::atomic<uint8_t> registry_readers_mode{0}; // 0 off, 1 CHECK (counted mutex), 2 effect (reader counts)
struct RegistryReaderStats {
 std::atomic<uint64_t> holds{0},blocked{0},blocked_ns{0},by_reader{0},by_reader_ns{0}; // CHECK
 std::atomic<uint64_t> reader_waits{0},reader_wait_ns{0},writers{0},drained{0},drain_ns{0},try_refused{0},timed_out{0}; // effect
 std::atomic<uint64_t> upgrades{0},nested{0},writer_in_reader{0};
};
RegistryReaderStats registry_reader_stats;
struct alignas(128) RegistryReaderSlot { std::atomic<int64_t> count{0}; };
constexpr unsigned kRegistryReaderSlots=256;
std::array<RegistryReaderSlot,kRegistryReaderSlots> registry_reader_counts{};
std::atomic<unsigned> registry_reader_next{0};
alignas(128) std::atomic<uint32_t> registry_writer_word{0};
alignas(128) std::atomic<uint32_t> registry_drain_word{0};
bool registry_writer_raised=false; // written and read with the base mutex held
std::atomic<bool> registry_holder_reader{false}; // CHECK: the mutex is held by a marked hold
thread_local unsigned registry_reader_depth=0;
int64_t RegistryNowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void RegistryNamed(const char* cause) {
 static std::array<std::atomic<bool>,3> named{};
 const std::string_view c=cause;
 const unsigned i=c=="principal_stack_changed" ? 0 : c=="nested_reader" ? 1 : 2;
 if(!named[i].exchange(true,std::memory_order_relaxed)) std::fprintf(stderr,"THREAD_REGISTRY_REFUSED cause=%s\n",cause);
}
// A thread keeps its first counter; past 256 threads counters are shared, still exact (counts are summed).
std::atomic<int64_t>& RegistryOwnCount() {
 thread_local const unsigned index=registry_reader_next.fetch_add(1,std::memory_order_relaxed)%kRegistryReaderSlots;
 return registry_reader_counts[index].count;
}
bool RegistryReadersIdle() {
 int64_t sum=0;
 for(const auto& slot:registry_reader_counts) sum+=slot.count.load(std::memory_order_seq_cst);
 return sum==0;
}
void RegistryReaderRelease(std::atomic<int64_t>& own) {
 own.fetch_sub(1,std::memory_order_seq_cst);
 if(registry_writer_word.load(std::memory_order_seq_cst)==0) return;
 registry_drain_word.fetch_add(1,std::memory_order_seq_cst);
 (void)Libs::LibKernel::SyncOnAddress::HostWakeWord(&registry_drain_word,sizeof(uint32_t),true);
}
void RegistryReaderEnter() {
#if defined(KYTY_FEX_TEST_HOOKS)
 LockOrderCheck(1,"child_registry_reader");
#endif
 auto& own=RegistryOwnCount();
 if(registry_reader_depth++) {
  // Same thread, already a reader: counted only (a mutex would have deadlocked here).
  own.fetch_add(1,std::memory_order_seq_cst);
  registry_reader_stats.nested.fetch_add(1,std::memory_order_relaxed);
  RegistryNamed("nested_reader");
  return;
 }
 int64_t start=0;
 for(;;) {
  own.fetch_add(1,std::memory_order_seq_cst);
  if(registry_writer_word.load(std::memory_order_seq_cst)==0) break;
  RegistryReaderRelease(own);
  if(!start) start=RegistryNowNs();
  const uint32_t seen=registry_writer_word.load(std::memory_order_seq_cst);
  if(!seen) continue;
  // Lowering the word changes it, so the sleep cannot miss it; the 100 ms cap only bounds an unavailable os_sync.
  if(Libs::LibKernel::SyncOnAddress::HostWaitWord(&registry_writer_word,seen,sizeof(uint32_t),100000000)==Libs::LibKernel::KERNEL_ERROR_EINVAL) std::this_thread::yield();
 }
 if(start) {
  registry_reader_stats.reader_waits.fetch_add(1,std::memory_order_relaxed);
  registry_reader_stats.reader_wait_ns.fetch_add(uint64_t(RegistryNowNs()-start),std::memory_order_relaxed);
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks|=1u<<1;
#endif
}
void RegistryReaderLeave() {
 if(--registry_reader_depth==0) {
#if defined(KYTY_FEX_TEST_HOOKS)
  lock_ranks&=~(1u<<1);
#endif
 }
 RegistryReaderRelease(RegistryOwnCount());
}
void RegistryLowerWord() {
 registry_writer_word.store(0,std::memory_order_seq_cst);
 (void)Libs::LibKernel::SyncOnAddress::HostWakeWord(&registry_writer_word,sizeof(uint32_t),true);
}
bool RegistryWriterExclude(std::chrono::steady_clock::time_point until,bool try_only) {
 if(registry_readers_mode.load(std::memory_order_relaxed)!=2) return true;
 auto& s=registry_reader_stats;
 if(registry_reader_depth) {
  // This thread's own count stays counted: try is refused, lock waits forever, as the non-recursive mutex did.
  s.writer_in_reader.fetch_add(1,std::memory_order_relaxed);
  RegistryNamed("writer_in_reader");
 }
 if(try_only && !RegistryReadersIdle()) { s.try_refused.fetch_add(1,std::memory_order_relaxed); return false; }
 registry_writer_word.store(1,std::memory_order_seq_cst);
 int64_t start=0;
 for(;;) {
  // The drain value is read before the counts: a release after the scan bumps it, so the wait below returns.
  const uint32_t seen=registry_drain_word.load(std::memory_order_seq_cst);
  if(RegistryReadersIdle()) break;
  if(try_only) { RegistryLowerWord(); s.try_refused.fetch_add(1,std::memory_order_relaxed); return false; }
  if(!start) start=RegistryNowNs();
  const auto now=std::chrono::steady_clock::now();
  if(now>=until) { RegistryLowerWord(); s.timed_out.fetch_add(1,std::memory_order_relaxed); return false; }
  const auto left=until==std::chrono::steady_clock::time_point::max() ? std::chrono::nanoseconds(1000000) : std::min<std::chrono::nanoseconds>(std::chrono::nanoseconds(1000000),std::chrono::duration_cast<std::chrono::nanoseconds>(until-now));
  if(Libs::LibKernel::SyncOnAddress::HostWaitWord(&registry_drain_word,seen,sizeof(uint32_t),uint64_t(std::max<int64_t>(1,left.count())))==Libs::LibKernel::KERNEL_ERROR_EINVAL) std::this_thread::yield();
 }
 registry_writer_raised=true;
 s.writers.fetch_add(1,std::memory_order_relaxed);
 if(start) { s.drained.fetch_add(1,std::memory_order_relaxed); s.drain_ns.fetch_add(uint64_t(RegistryNowNs()-start),std::memory_order_relaxed); }
 return true;
}
void RegistryWriterLower() {
 if(!registry_writer_raised) return;
 registry_writer_raised=false;
 RegistryLowerWord();
}
#if defined(KYTY_FEX_GUEST)
// Replaces "std::lock_guard registry(child_registry_mutex);" at the marked holds,
// and the principal's stack record (Principal). Off: exactly that lock and that store.
struct RegistryReadHold {
 const bool lean=X86HleLean(2); // The lean HLE bridge bit 2: no R, and no inventory read until the destructor
 const bool lean_previous=x86_hle_lean_hold;
 const uint8_t mode=registry_readers_mode.load(std::memory_order_relaxed);
 bool reader=false;
 RegistryReadHold() {
  if(lean) { x86_hle_lean_hold=true; return; }
  if(mode==2) { RegistryReaderEnter(); reader=true; return; }
  if(mode!=1) { child_registry_mutex.lock(); return; }
  auto& s=registry_reader_stats;
  s.holds.fetch_add(1,std::memory_order_relaxed);
  if(!child_registry_mutex.try_lock()) {
   const bool by_reader=registry_holder_reader.load(std::memory_order_relaxed);
   const int64_t start=RegistryNowNs();
   child_registry_mutex.lock();
   const auto waited=uint64_t(RegistryNowNs()-start);
   s.blocked.fetch_add(1,std::memory_order_relaxed); s.blocked_ns.fetch_add(waited,std::memory_order_relaxed);
   if(by_reader) { s.by_reader.fetch_add(1,std::memory_order_relaxed); s.by_reader_ns.fetch_add(waited,std::memory_order_relaxed); }
  }
  registry_holder_reader.store(true,std::memory_order_relaxed);
 }
 ~RegistryReadHold() {
  if(lean) { x86_hle_lean_hold=lean_previous; return; }
  if(reader) { RegistryReaderLeave(); return; }
  if(mode==1) registry_holder_reader.store(false,std::memory_order_relaxed);
  child_registry_mutex.unlock();
 }
 RegistryReadHold(const RegistryReadHold&)=delete;
 RegistryReadHold& operator=(const RegistryReadHold&)=delete;
 // The principal thread's stack, recorded under R. A reader stores nothing while it is unchanged (the only reader-time
 // write of these holds); a change upgrades to a writer before G and before any inventory read.
 void Principal(uint64_t stack,uint64_t size) {
  if(lean) return; // without R a store would race the inventories of other bridges; this hold reads none
  if(reader) {
   if(principal_stack_guest==stack && principal_stack_size==size) return;
   RegistryReaderLeave(); reader=false;
   child_registry_mutex.lock(); // the destructor now unlocks it (mode 2: never marked as a CHECK holder)
   registry_reader_stats.upgrades.fetch_add(1,std::memory_order_relaxed);
   RegistryNamed("principal_stack_changed");
  }
  principal_stack_guest=stack; principal_stack_size=size;
 }
};
#endif
// PERF thread_registry, from ThreadModelReport (every 5 s), only with bit 32 resolved.
void RegistryReadersReport(double seconds) {
 const auto mode=registry_readers_mode.load(std::memory_order_relaxed);
 if(!mode) return;
 auto& s=registry_reader_stats;
 const auto take=[](std::atomic<uint64_t>& v) { return v.exchange(0,std::memory_order_relaxed); };
 const auto ms=[](uint64_t ns) { return double(ns)/1e6; };
 const auto holds=take(s.holds),blocked=take(s.blocked),blocked_ns=take(s.blocked_ns),by_reader=take(s.by_reader),by_reader_ns=take(s.by_reader_ns);
 const auto reader_waits=take(s.reader_waits),reader_wait_ns=take(s.reader_wait_ns),writers=take(s.writers),drained=take(s.drained),drain_ns=take(s.drain_ns);
 std::printf("PERF thread_registry %.1fs: mode=%s holds=%llu blocked=%llu:%.1f by_reader=%llu:%.1f reader_waits=%llu:%.1f writers=%llu drained=%llu:%.1f try_refused=%llu timed_out=%llu upgrades=%llu nested=%llu writer_in_reader=%llu\n",
             seconds,mode==2 ? "effect" : "check",(unsigned long long)holds,(unsigned long long)blocked,ms(blocked_ns),(unsigned long long)by_reader,ms(by_reader_ns),
             (unsigned long long)reader_waits,ms(reader_wait_ns),(unsigned long long)writers,(unsigned long long)drained,ms(drain_ns),
             (unsigned long long)take(s.try_refused),(unsigned long long)take(s.timed_out),(unsigned long long)take(s.upgrades),(unsigned long long)take(s.nested),(unsigned long long)take(s.writer_in_reader));
}
#endif
