// SPDX-License-Identifier: GPL-2.0-only
// Lock ranks held by each guest thread: E 0 < child registry 1 < memory guard 2 (recursive) < semaphore registry 3. Every FEX
// build tracks them (the fault bridges and the sleep and signal paths read them). Test builds also check every acquisition and
// blocking point against the ranks already held; a violation is counted with its site, never corrected.
// shortcut: semaphore object mutexes (waited on through std::condition_variable) and direct uses of the memory mutex
// outside FiberMemoryGuard stay unchecked; upgrade with condition_variable_any if the witness must cover them.
#if defined(KYTY_FEX_GUEST)
thread_local unsigned lock_ranks=0,memory_depth=0;
std::atomic<uint64_t> lock_checks{0},lock_violations{0};
std::atomic<const char*> lock_violation_site{nullptr};
// kind: 0 E, 1 registry, 2 memory guard, 3 semaphore registry, 4 blocking point (only E may be held, it is being released).
void LockOrderCheck(unsigned kind,const char* site) {
#if defined(KYTY_FEX_TEST_HOOKS)
 static constexpr unsigned forbidden[]={~0u,~1u,~7u,~7u,~1u};
 ++lock_checks;
 if((lock_ranks|(memory_depth ? 4u : 0u)) & forbidden[kind]) { if(lock_violations++==0) lock_violation_site=site; }
#else
 (void)kind; (void)site;
#endif
}
template<unsigned R,typename Mutex=std::mutex> struct RankedMutex {
 Mutex m;
 void lock() { LockOrderCheck(R,R==1 ? "child_registry" : "sema_registry"); m.lock(); lock_ranks|=1u<<R; }
 bool try_lock() { if(!m.try_lock()) return false; lock_ranks|=1u<<R; return true; }
 bool try_lock_until(std::chrono::steady_clock::time_point until) { LockOrderCheck(R,"child_registry"); if(!m.try_lock_until(until)) return false; lock_ranks|=1u<<R; return true; }
 void unlock() { lock_ranks&=~(1u<<R); m.unlock(); }
};
using RegistryBaseMutex=RankedMutex<1,std::timed_mutex>;
using SemaRegistryMutex=RankedMutex<3>;
void MemoryGuardOrder(bool enter) { if(enter) { LockOrderCheck(2,"memory_guard"); ++memory_depth; } else --memory_depth; }
const bool memory_guard_hook=(Libs::LibKernel::Memory::SetMemoryGuardHook(MemoryGuardOrder),true);
#else
using RegistryBaseMutex=std::mutex;
using SemaRegistryMutex=std::mutex;
#endif

#if defined(KYTY_FEX_GUEST)
// The existing mutex serializes witness writers. A single atomic snapshot never waits for its owner.
struct RegistryOwner { uint64_t sequence,tid,hle,incarnation,state; bool stable; };
#if defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
thread_local RegistryProbe* registry_probe_tag=nullptr;
void RegistryRawAcquire();
#endif
// Thread model bit 32 (registryReaders.inc.h): with the base mutex held, a writer raises the reader word and
// drains the per-thread reader counts (try: refused without blocking a reader); false = not excluded, the caller returns
// the base mutex. The lowering runs before the base unlock. Both are no-ops unless the bit's effect is on.
bool RegistryWriterExclude(std::chrono::steady_clock::time_point until,bool try_only);
void RegistryWriterLower();
struct RegistryMutex: private RegistryBaseMutex {
 std::atomic<uint64_t> sequence_guest{0},tid_guest{0},hle_guest{0},incarnation_guest{0},state_guest{0};
 void PublishOwner();
 void lock(); // fexGuest.cpp, next to PublishOwner
 bool try_lock() {
  if(!RegistryBaseMutex::try_lock()) return false;
  if(!RegistryWriterExclude(std::chrono::steady_clock::time_point::max(),true)) { RegistryBaseMutex::unlock(); return false; }
  PublishOwner(); return true;
 }
 bool try_lock_until(std::chrono::steady_clock::time_point until) {
  if(!RegistryBaseMutex::try_lock_until(until)) return false;
  if(!RegistryWriterExclude(until,false)) { RegistryBaseMutex::unlock(); return false; }
  PublishOwner(); return true;
 }
 void unlock() { ++sequence_guest; state_guest.store(0); ++sequence_guest; RegistryWriterLower(); RegistryBaseMutex::unlock(); }
 RegistryOwner OwnerGuest() const {
  const auto sequence=sequence_guest.load();
  RegistryOwner owner{sequence,tid_guest.load(),hle_guest.load(),incarnation_guest.load(),state_guest.load(),false};
  owner.stable=!(sequence&1) && sequence==sequence_guest.load();
  return owner;
 }
};
#else
using RegistryMutex=RegistryBaseMutex;
#endif
