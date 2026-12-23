// SPDX-License-Identifier: GPL-2.0-only
// The thread model (bit 1 of ThreadModelBits, on in this build): the guest thread primitives that never
// sleep are served at the HLE entry, before E, the pthread handle registry and the dispatch, the way an x86 host calls the
// same native bodies directly:
//  - mutex lock and trylock (LibKernel and Posix): a native trylock on the cached native object. A miss (held, unknown
//    token, suspended wait on this thread) takes the unchanged full path, which waits there with E released.
//  - mutex unlock: the native unlock on the cached object. An error (not the owner) changed nothing: the full path redoes it.
//  - PthreadYield: the native yield.
//  - UmtxOp WAKE: the native WakeGuest by guest address. UmtxOp WAIT without timeout whose word already differs: 0 at once.
//    A WAIT that would sleep takes the full path, which publishes its word and releases E for exception delivery.
// Admission is HleLeafAdmit (rendezvous phase Guest with no request, no pending exception, no E hold, no boot callback,
// fiber or retained init). A thread served here holds no E, as in JIT code, and acknowledges a rendezvous on its return
// to JIT code; nothing here sleeps, so a rendezvous waits at most for one native mutex section or one WakeGuest.
// A guest mutex cell or wait word is read only through the hle_fastpath_on host-rights memo, never a Mach call; a
// memo miss takes the full path. The mutex full path fills the memo (HlePointer); the umtx WAIT full path does not (Mach
// copy of GuestWaitWord), so a WAIT is served only once another HLE of this thread proved the same host region
// readable. A rendezvous signal acknowledges only in JIT code (RendezvousAck), never in a handler here.
// Prerequisite: the HLE fast path (hle_fastpath_on), else one THREAD_MODEL_PREREQ
// line and the model stays off. The mutex token cache lives in pthreadHandles.cpp (PthreadMutexDirect).
// The check mode (off in this build): same admission and classification, nothing served (CHECK wins over 1). It also compares
// the guest prefix of a cached mutex (256 bytes) with its native mirror (prefix_diff): the effect no longer copies it.
// "PERF thread_model" on stdout every 5 s; counts are flushed per thread every 256
// entries (the clock is read at a flush, never per entry), so up to 255 entries per thread show in a later line. Each
// refusal cause is named once on stderr (THREAD_MODEL_REFUSED cause=... fn=...).
// shortcut: the cell/word read checks host rights only, not the guest's logical CPU rights (full path: MemoryInterval);
// upgrade if a guest protects a page holding a mutex cell or a wait word.
// The thread model is a bit set (ThreadModelBits): 1 = the entry service above; 2 = E
// with per-thread reader slots (epochSlots.inc.h, read there); 4 = direct umtx waits, below; 8 = the neutral CP
// authority as a reader of E (GpuCodeAuthority in fexGuest.cpp); 16 = host waits, below; 32 = the
// child registry R with reader counts for the read-only bridge holds (registryReaders.inc.h; CHECK keeps the
// mutex and counts). 4, 8, 16 and 32 need 1, else one THREAD_MODEL_PREREQ missing=bit1 line and they are ignored. 1 alone keeps
// exactly the entry service above.
// Bit 8: on any host thread (g == nullptr) outside an AuthorityStopWorld scope (unmap, reserve fixed,
// guard restore, AvPlayer texture: VM or alias changes, which the CP runs too), GpuCodeAuthority takes E shared by try (after a free
// init reservation and outside a runtime PRX publication, both checked again once E is held) instead of E exclusive and a
// rendezvous: no signal, no acknowledgment, no writer wait for the HLE readers. Registry, memory guard, inventory and
// Allows are unchanged; a seq_cst fence follows the take and precedes the release. Guest JIT stores are no longer parked
// during the CP operation: a compare-then-write (draw attachment, PM4 prefix packet) is no longer atomic against them,
// as on hardware and in the x86 hosts. Guest-thread and marked authorities keep the rendezvous. CHECK with 8:
// the rendezvous stays; the census (e_writers=) counts the cp_auth episodes bit 8 would serve.
// Bit 4: an umtx WAIT without timeout whose word equals the value (or is not in the memo) sleeps here,
// before E, on the guest word itself (SyncOnAddress::WaitGuestDirect64: os_sync_wait_on_address on its host address,
// compared atomically by the kernel, so a guest store followed by WAKE cannot be missed and an unreadable word is an
// EFAULT, never a host fault). No E, registry, entry lock, Mach copy or 10 ms poll while it sleeps. WakeGuest wakes both
// populations under one count: the full path's portable waiters, then the direct sleepers (SetGuestDirectWaits).
// Rendezvous: before sleeping the thread publishes what EpochBlockGuest::ReleaseNativeWait publishes (hle_calls of this
// entry as wait_release_hle with native_wait_release on a child, released_hle_name, umtx_wait_guest), then phase Parked:
// a rendezvous claims it without a signal and the PRX loader counts it as a native waiter (wait kind 3), as the full
// path's WaitGuest64. It never returns to Guest without E: after any wake it takes E shared (parked behind any writer,
// so behind any rendezvous still holding it), clears the publication under E, sets Guest and releases E, exactly as the
// end of a blocking dispatch. A fast return without E is refused by design: a rendezvous stores its request then reads
// the phase with acquire only, so a Parked->Guest store and a request load could both read stale values.
// New direct waits are refused during a runtime PRX publication (loader); a sleeper already published stays a native
// waiter for it. Exception, stop, guest signal, EFAULT and an unavailable os_sync leave through E to the full path,
// which redoes the WAIT and owns errno, EINTR and halts. An exception raiser wakes the published word
// (InterruptGuestWaiters); a wake that lands before the sleep, or a stop, is caught by the 100 ms slice (counted slice;
// after_slice counts a word found already changed just after a slice, the upper bound of lost wakes). Timed waits stay on the full path
// (ETIMEDOUT needs errno written under E). A WAKE for count n wakes at most n sleepers over both populations.
// CHECK with bit 4: the same tests, nothing sleeps here (wait_eligible). With or without CHECK, any bit set times every
// blocking HLE's E release and retake (EpochBlockGuest): PERF thread_model waits=kind:n:slept_ms:retake_ms.
// Bit 16: a blocked guest thread waits on a host primitive woken by its producer, not on a poll.
//  - Timed umtx WAIT: as bit 4 (same admission, publication, Parked phase, word compared by the kernel, WakeGuest and
//    InterruptGuestWaiters wake it), with the guest's relative timespec read through the memo and slept as host timeouts
//    of at most 100 ms up to its deadline. At the deadline it leaves through E to the full path with a marker
//    (umtx_direct_timeout_*, this entry's hle and word): UmtxCall then returns ETIMEDOUT (errno under E) instead of
//    sleeping again, unless the word changed meanwhile (0, as before). A deadline reached during an exception or a
//    signal is not marked: the full path redoes the whole WAIT (longer total wait, accepted).
//  - Equeue (the full path's KernelWaitEqueuePinned, E released, outputs and R/G unchanged): the 1 ms sleep between
//    queue polls becomes a host wait on the queue's wake generation, bumped under the queue mutex by every AddEvent,
//    TriggerEvent and Close (the only sites that signal its condition variable), so a GPU or flip interrupt wakes the
//    waiter at once. Timeout, the next queue timer and a 10 ms stop slice bound each wait (EventQueue::SetExactWake).
//  - Not served (named, decided on waits=): CondWait (wait-cell and guest mutex handoff), semaphores (loader ticket, wait kind
//    2) and event flags already sleep on a condition variable their producer notifies; sleeps would pay the 100 ms
//    safety slice on each exception delivery (the raiser only wakes the published umtx word).
// CHECK with 16: nothing sleeps here (timed_eligible) and equeue keeps its 1 ms polls; bit16=0,equeue:... counts the polls.
enum : uint8_t { ThreadKindNone, ThreadKindLock, ThreadKindTrylock, ThreadKindUnlock, ThreadKindYield, ThreadKindUmtx, ThreadKinds };
struct ThreadModel { bool on=false, check=false, waits=false, cp_reader=false, host_waits=false, registry_readers=false; };
const ThreadModel thread_model_config=[] {
#if defined(KYTY_FEX_GUEST)
 const unsigned bits=ThreadModelBits();
#else
 const unsigned bits=3; // no E slots or census in this build
#endif
 ThreadModel m{(bits&1)!=0,false,(bits&5)==5,(bits&9)==9,(bits&17)==17,(bits&33)==33};
 if((bits&60) && !(bits&1)) std::fputs("THREAD_MODEL_PREREQ missing=bit1\n",stderr);
 if(!m.on && !m.check) return ThreadModel{};
#if !defined(KYTY_HLE_LEAF_FALLBACKS)
 std::fputs("THREAD_MODEL_PREREQ missing=build\n",stderr);
 return ThreadModel{};
#else
 if(!hle_fastpath_on) { std::fputs("THREAD_MODEL_PREREQ missing=hle_fastpath\n",stderr); return ThreadModel{}; }
 std::fprintf(stderr,"THREAD_MODEL on=%d check=%d effect=%d leaf=%d waits=%d e_slots=%d cp_reader=%d host_waits=%d registry_readers=%d\n",int(m.on),int(m.check),int(m.on && !m.check),0,int(m.waits),int(vm_epoch.slots),int(m.cp_reader && !m.check),int(m.host_waits && !m.check),m.registry_readers ? (m.check ? 1 : 2) : 0);
#if defined(KYTY_FEX_GUEST)
 // Bit 32: set here, at static initialization, before any guest thread takes the registry (CHECK: counted mutex).
 if(m.registry_readers) {
  registry_readers_mode.store(m.check ? 1 : 2,std::memory_order_relaxed);
  std::fprintf(stderr,"THREAD_REGISTRY on mode=%s slots=%u\n",m.check ? "check" : "effect",kRegistryReaderSlots);
 }
#endif
 // Bit 16 sleeps timed WAITs directly too: WakeGuest must reach them even without bit 4.
 if((m.waits || m.host_waits) && !m.check) Libs::LibKernel::SyncOnAddress::SetGuestDirectWaits(true);
 if((m.host_waits || (bits&65)==65) && !m.check) Libs::LibKernel::EventQueue::SetExactWake(true);
 return m;
#endif
}();
#if defined(KYTY_FEX_GUEST)
// Bit 8 effect on this thread: any host thread (no guest State g), outside an AuthorityStopWorld scope (VM or alias
// change), model effect only (not CHECK).
bool ThreadModelCpReader() { return thread_model_config.cp_reader && !thread_model_config.check && g==nullptr && !authority_stop_world; }
// Bit 8 refusals before or after the E take, each named once on stderr (THREAD_MODEL_REFUSED cause=cp_reader_<x>).
void ThreadModelCpReaderRefused(const char* cause) {
 static std::array<std::atomic<bool>,4> named{};
 const std::string_view c=cause;
 const unsigned i=c=="busy" ? 0 : c=="loader" ? 1 : c=="retained" ? 2 : 3;
 if(!named[i].exchange(true,std::memory_order_relaxed)) std::fprintf(stderr,"THREAD_MODEL_REFUSED cause=cp_reader_%s fn=-\n",cause);
}
#endif
// Import::thread_model_kind, set at load for an admitted import (AddImportThunk).
uint8_t ThreadModelKind([[maybe_unused]] const std::string& name,[[maybe_unused]] const std::string& nid,[[maybe_unused]] const HleSignature* signature) {
 if(!thread_model_config.on && !thread_model_config.check) return ThreadKindNone;
#if defined(KYTY_HLE_LEAF_FALLBACKS)
 if(name=="LibKernel::PthreadMutexLock" || name=="Posix::pthread_mutex_lock") return ThreadKindLock;
 if(name=="LibKernel::PthreadMutexTrylock" || name=="Posix::pthread_mutex_trylock") return ThreadKindTrylock;
 if(name=="LibKernel::PthreadMutexUnlock" || name=="Posix::pthread_mutex_unlock") return ThreadKindUnlock;
 if(name=="LibKernel::PthreadYield") return ThreadKindYield;
 if(UmtxBinding(name,nid,signature)) return ThreadKindUmtx;
#endif
 return ThreadKindNone;
}
#if defined(KYTY_HLE_LEAF_FALLBACKS)
enum : unsigned { ThreadCauseServed, ThreadCauseEligible, ThreadCauseAdmit, ThreadCauseCell, ThreadCauseUncached, ThreadCauseBusy, ThreadCauseUnlockError, ThreadCauseSuspended, ThreadCauseEqual, ThreadCauseTimeout, ThreadCauseSignal, ThreadCauseStop, ThreadCauseShape, ThreadCauseWakeError, ThreadCauseLoader, ThreadCausePrefixDiff,
 ThreadCauseWaited, ThreadCauseWaitEligible, ThreadCauseSlice, ThreadCauseAfterSlice, ThreadCauseException, ThreadCauseFault, ThreadCauseUnavailable, ThreadCauseOrigin, ThreadCauseDepth,
 UmtxTimedEligible, UmtxTimedWaited, UmtxTimedOut, ThreadCauses };
constexpr const char* kThreadCause[ThreadCauses]={"served","eligible","admit","cell","uncached","busy","unlock_error","suspended_wait","equal","timeout","signal","stop","shape","wake_error","loader","prefix_diff",
 "waited","wait_eligible","slice","after_slice","exception","fault","unavailable","origin","depth",
 "timed_eligible","timed_waited","timed_out"};
constexpr const char* kThreadKind[ThreadKinds]={"none","lock","trylock","unlock","yield","umtx"};
struct ThreadModelCount {
 std::array<std::array<std::atomic<uint64_t>,ThreadCauses>,ThreadKinds> n{};
 std::array<std::atomic<bool>,ThreadCauses> named{};
 std::atomic<int64_t> reported_ns{0};
};
ThreadModelCount thread_model_count;
thread_local std::array<std::array<uint32_t,ThreadCauses>,ThreadKinds> thread_model_local{};
thread_local uint32_t thread_model_pending=0;
// Every blocking HLE's E release (EpochBlockGuest::ReleaseImpl) and retake (Reacquire), by kind of its service name.
enum : unsigned { T10WaitUmtx, T10WaitMutex, T10WaitCond, T10WaitSema, T10WaitFlag, T10WaitEqueue, T10WaitSleep, T10WaitOther, T10WaitKinds };
constexpr const char* kThreadWait[T10WaitKinds]={"umtx","mutex","cond","sema","flag","equeue","sleep","other"};
struct ThreadModelWaits {
 std::array<std::atomic<uint64_t>,T10WaitKinds> n{},slept_ns{},retake_ns{};
 std::atomic<uint64_t> direct_sleep_ns{0}; // bit 4: time asleep in WaitGuestDirect64, E not held
};
ThreadModelWaits thread_model_waits;
thread_local int64_t thread_model_released_ns=0;
int64_t ThreadModelNowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// 0 when the model is off: the caller then times nothing.
int64_t ThreadModelClock() { return thread_model_config.on || thread_model_config.check ? ThreadModelNowNs() : 0; }
void ThreadModelReleased() { thread_model_released_ns=ThreadModelClock(); }
void ThreadModelRetaken(const char* name,int64_t asked_ns) {
 if(!asked_ns) return;
 const std::string_view n=name ? name : "";
 const auto has=[&](const char* part) { return n.find(part)!=std::string_view::npos; };
 const unsigned kind=has("Umtx") ? T10WaitUmtx : has("utexLock") || has("utex_lock") || has("utexTimedlock") || has("utex_timedlock") ? T10WaitMutex :
                     has("Cond") || has("cond_") ? T10WaitCond : has("Sema") || has("sem_") ? T10WaitSema : has("EventFlag") ? T10WaitFlag :
                     has("Equeue") ? T10WaitEqueue : has("leep") ? T10WaitSleep : T10WaitOther;
 // Bit 16 (CHECK included): each blocking kind the host waits leave on the full path is named once (plan, refusals).
 if(thread_model_config.host_waits) {
  static std::array<std::atomic<bool>,T10WaitKinds> named{};
  constexpr const char* kUmtxTimedRefused[T10WaitKinds]={nullptr,nullptr,"timed_cond_r6","timed_sema_ticket","timed_flag","timed_equeue_output","timed_sleep_exception",nullptr};
  if(kUmtxTimedRefused[kind] && !named[kind].exchange(true,std::memory_order_relaxed)) std::fprintf(stderr,"THREAD_MODEL_REFUSED cause=%s fn=%s\n",kUmtxTimedRefused[kind],name ? name : "-");
 }
 auto& w=thread_model_waits;
 w.n[kind].fetch_add(1,std::memory_order_relaxed);
 if(thread_model_released_ns && asked_ns>thread_model_released_ns) w.slept_ns[kind].fetch_add(uint64_t(asked_ns-thread_model_released_ns),std::memory_order_relaxed);
 w.retake_ns[kind].fetch_add(uint64_t(std::max<int64_t>(0,ThreadModelNowNs()-asked_ns)),std::memory_order_relaxed);
 thread_model_released_ns=0;
}
void ThreadModelReport() {
 const int64_t now=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
 auto& c=thread_model_count;
 auto last=c.reported_ns.load(std::memory_order_relaxed);
 if(last==0) { c.reported_ns.compare_exchange_strong(last,now,std::memory_order_relaxed); return; }
 if(now-last<5000000000 || !c.reported_ns.compare_exchange_strong(last,now,std::memory_order_relaxed)) return;
 char text[4096]; int used=std::snprintf(text,sizeof(text),"PERF thread_model %.1fs: on=%d check=%d",double(now-last)/1e9,int(thread_model_config.on),int(thread_model_config.check));
 for(unsigned kind=ThreadKindLock;kind<ThreadKinds;++kind) {
  if(used<0 || used>=int(sizeof(text))) break;
  used+=std::snprintf(text+used,sizeof(text)-size_t(used)," %s=",kThreadKind[kind]);
  bool first=true;
  for(unsigned cause=0;cause<ThreadCauses && used>=0 && used<int(sizeof(text));++cause) {
   const auto value=c.n[kind][cause].exchange(0,std::memory_order_relaxed);
   if(!value && cause!=ThreadCauseServed) continue;
   used+=std::snprintf(text+used,sizeof(text)-size_t(used),"%s%s:%llu",first ? "" : ",",kThreadCause[cause],(unsigned long long)value);
   first=false;
  }
 }
 for(unsigned kind=0;kind<T10WaitKinds && used>=0 && used<int(sizeof(text));++kind) {
  auto& w=thread_model_waits;
  used+=std::snprintf(text+used,sizeof(text)-size_t(used),"%s%s:%llu:%.1f:%.1f",kind ? "," : " waits=",kThreadWait[kind],(unsigned long long)w.n[kind].exchange(0,std::memory_order_relaxed),
                      double(w.slept_ns[kind].exchange(0,std::memory_order_relaxed))/1e6,double(w.retake_ns[kind].exchange(0,std::memory_order_relaxed))/1e6);
 }
 if(used>=0 && used<int(sizeof(text))) {
  auto& e=epoch_slot_stats;
  used+=std::snprintf(text+used,sizeof(text)-size_t(used)," direct_sleep_ms=%.1f e_slots=%d,reader_waits:%llu:%.1f,writers:%llu:%.1f,try_refused:%llu",
                      double(thread_model_waits.direct_sleep_ns.exchange(0,std::memory_order_relaxed))/1e6,int(vm_epoch.slots),
                      (unsigned long long)e.reader_waits.exchange(0,std::memory_order_relaxed),double(e.reader_wait_ns.exchange(0,std::memory_order_relaxed))/1e6,
                      (unsigned long long)e.writers.exchange(0,std::memory_order_relaxed),double(e.drain_ns.exchange(0,std::memory_order_relaxed))/1e6,
                      (unsigned long long)e.try_refused.exchange(0,std::memory_order_relaxed));
 }
 for(unsigned kind=0;kind<CensusWriterKinds && used>=0 && used<int(sizeof(text));++kind) {
  auto& w=epoch_writer_census;
  used+=std::snprintf(text+used,sizeof(text)-size_t(used),"%s%s:%llu:%llu:%.1f:%.1f",kind ? "," : " e_writers=",kCensusWriterNames[kind],(unsigned long long)w.n[kind].exchange(0,std::memory_order_relaxed),
                      (unsigned long long)w.refused[kind].exchange(0,std::memory_order_relaxed),double(w.acquire_ns[kind].exchange(0,std::memory_order_relaxed))/1e6,
                      double(w.hold_ns[kind].exchange(0,std::memory_order_relaxed))/1e6);
 }
 if(used>=0 && used<int(sizeof(text))) {
  // Pinned equeue waits (full path), whatever the mode: waits:slept:sleeps:exact_wakes:sleep_ms:lock_miss.
  const auto q=Libs::LibKernel::EventQueue::TakePinnedWaitStats();
  used+=std::snprintf(text+used,sizeof(text)-size_t(used)," bit16=%d,equeue:%llu:%llu:%llu:%llu:%.1f:%llu",int(thread_model_config.host_waits && !thread_model_config.check),
                      (unsigned long long)q.waits,(unsigned long long)q.slept,(unsigned long long)q.slices,(unsigned long long)q.exact,double(q.sleep_ns)/1e6,(unsigned long long)q.lock_miss);
 }
 std::printf("%s mutex_cached=%llu mutex_overflow=%llu\n",text,(unsigned long long)PthreadMutexCached(),(unsigned long long)PthreadMutexOverflow());
#if defined(KYTY_FEX_GUEST)
 RegistryReadersReport(double(now-last)/1e9);
#endif
 std::fflush(stdout);
}
void ThreadModelCountAdd(uint8_t kind,unsigned cause) {
 ++thread_model_local[kind][cause];
 if(++thread_model_pending<256) return;
 thread_model_pending=0;
 for(unsigned k=0;k<ThreadKinds;++k) for(unsigned i=0;i<ThreadCauses;++i) {
  auto& v=thread_model_local[k][i];
  if(v) { thread_model_count.n[k][i].fetch_add(v,std::memory_order_relaxed); v=0; }
 }
 ThreadModelReport();
}
// One aligned guest word, read without E only when the host-rights memo of this thread proves it readable.
bool ThreadModelRead(uint64_t guest,uint64_t* value) {
 if(guest==0 || guest%alignof(uint64_t) || !Common::GuestMemory::Valid(guest,sizeof(uint64_t))) return false;
 const auto host=Common::GuestMemory::HostAddress(guest,sizeof(uint64_t));
 if(!HostRightsHit(host,sizeof(uint64_t))) return false;
 // The memo can be stale by the time of the load: a fault returns false (full path). The aligned 32 byte block, within the
 // word's page, goes as aligned 8 byte loads, so the word is never torn.
 uint64_t block[4];
 if(!kyty_guest_copy_fixup(block,reinterpret_cast<const void*>(host&~uint64_t{31}),sizeof(block))) return false;
 std::atomic_thread_fence(std::memory_order_acquire);
 *value=block[(host&31)/8];
 return true;
}
// Bit 4: one umtx WAIT (no timeout) slept here on the guest word, see the header. Returns ThreadCauseServed (RAX 0, the caller
// completes the entry), ThreadCauseWaitEligible (CHECK) or the refusal that sends the call to the full path. Admitted by
// HleLeafAdmit: rendezvous_current set, phase Guest, no request, no exception, no E held, no fiber.
constexpr uint64_t kDirectWaitSliceNs=100000000; // 100 ms: bounds a lost exception wake and a stop, never the WAKE path
// timeout_ns (bit 16): a timed WAIT's relative timeout; at the deadline it returns UmtxTimedOut with the marker set.
unsigned ThreadModelWait(const Import& import,uint64_t guest,uint64_t value,bool effect,uint64_t timeout_ns=0) {
 using namespace Libs::LibKernel;
 auto* const p=rendezvous_current;
 if(guest%alignof(uint64_t) || !Common::GuestMemory::Valid(guest,sizeof(uint64_t))) return ThreadCauseShape;
 if(runtime_module_epoch.load(std::memory_order_acquire)&1) return ThreadCauseLoader;
 if(g->call_depth!=1 || g->hle_calls==UINT64_MAX) return ThreadCauseDepth; // the wait origin is only defined at depth 1
 if(p->wait_release_hle.load(std::memory_order_acquire) || p->sema_release_hle.load(std::memory_order_acquire) || p->sema_release_token || p->sema_release_ticket || p->native_wait_release) return ThreadCauseOrigin;
 if(PthreadHasAnyPendingSignal(PthreadSelfOrNull())) return ThreadCauseSignal;
 if(!effect) return timeout_ns ? UmtxTimedEligible : ThreadCauseWaitEligible;
 // Publication of EpochBlockGuest::ReleaseNativeWait for this entry: the origin is the hle_calls it will complete.
 ++g->hle_calls; call_hle_guest=g->hle_calls;
 const bool origin=g->child;
 if(origin) { p->native_wait_release=true; p->wait_release_hle.store(g->hle_calls,std::memory_order_release); }
 p->released_hle_name=import.dbg_name.c_str();
 p->umtx_wait_guest.store(guest,std::memory_order_relaxed);
 RendezvousPhaseSet(RendezvousPhase::Parked);
 // Pairs with the raiser's fence before it reads umtx_wait_guest (as UmtxCall): either it wakes this word or the loop
 // below sees its bit.
 std::atomic_thread_fence(std::memory_order_seq_cst);
 const int64_t slept_from=ThreadModelNowNs();
 const int64_t deadline=timeout_ns ? slept_from+int64_t(timeout_ns) : 0; // timeout_ns is capped at 1e18 by the caller
 unsigned cause=ThreadCauseServed;
 for(bool sliced=false;;) {
  if(p->pending_exception_mask.load(std::memory_order_acquire)!=0) { cause=ThreadCauseException; break; }
  if(first_stop_state.load(std::memory_order_acquire)) { cause=ThreadCauseStop; break; }
  if(PthreadHasAnyPendingSignal(PthreadSelfOrNull())) { cause=ThreadCauseSignal; break; }
  const int64_t asked=sliced ? ThreadModelNowNs() : 0;
  uint64_t slice=kDirectWaitSliceNs;
  if(deadline) {
   const int64_t left=deadline-ThreadModelNowNs();
   if(left<=0) { cause=UmtxTimedOut; break; }
   slice=std::min<uint64_t>(slice,uint64_t(left));
  }
  const int result=SyncOnAddress::WaitGuestDirect64(guest,value,slice);
  // after_slice: a word found already changed (return under 50 us) right after a slice expired, so its WAKE never
  // reached this sleeper: the upper bound of lost wakes. A slice alone is only an idle 100 ms.
  if(result==OK) { if(sliced && ThreadModelNowNs()-asked<50000) ThreadModelCountAdd(ThreadKindUmtx,ThreadCauseAfterSlice); break; } // woken, or the word differs
  sliced=false;
  if(result==KERNEL_ERROR_ETIMEDOUT) {
   if(deadline && ThreadModelNowNs()>=deadline) { cause=UmtxTimedOut; break; }
   ThreadModelCountAdd(ThreadKindUmtx,ThreadCauseSlice); sliced=true; continue;
  }
  if(result==KERNEL_ERROR_EINTR) continue;
  cause=result==KERNEL_ERROR_EFAULT ? ThreadCauseFault : ThreadCauseUnavailable;
  break;
 }
 thread_model_waits.direct_sleep_ns.fetch_add(uint64_t(std::max<int64_t>(0,ThreadModelNowNs()-slept_from)),std::memory_order_relaxed);
 // Back to Guest only through E (header): parked behind any writer, the publication is cleared under E.
 EpochLockShared("thread-model-wake",PthreadCurrentToken(),0);
 p->umtx_wait_guest.store(0,std::memory_order_relaxed);
 if(origin) { p->wait_release_hle.store(0,std::memory_order_release); p->native_wait_release=false; }
 p->released_hle_name=nullptr;
 if(cause==UmtxTimedOut) { umtx_direct_timeout_hle=g->hle_calls; umtx_direct_timeout_guest=guest; } // the full path's call_hle_guest
 --g->hle_calls; // the caller counts the completed entry; a refusal leaves it to the full path
 // A served return reaches JIT code without a full-path exit: an exception or guest signal that arrived meanwhile is
 // left to the full path (its WAIT then finds the word changed, or waits and is interrupted), as UmtxCall's last checks.
 if(cause==ThreadCauseServed && p->pending_exception_mask.load(std::memory_order_acquire)!=0) cause=ThreadCauseException;
 if(cause==ThreadCauseServed && PthreadHasAnyPendingSignal(PthreadSelfOrNull())) cause=ThreadCauseSignal;
 RendezvousPhaseSet(RendezvousPhase::Guest);
 EpochUnlockShared();
 if(cause==ThreadCauseServed) ThreadModelCountAdd(ThreadKindUmtx,timeout_ns ? UmtxTimedWaited : ThreadCauseWaited);
 return cause;
}
// True: served, RAX holds the guest result; the caller completes the entry as the leaf path does. False: full path.
bool ThreadModelServe(const Import& import,FEXCore::Core::CPUState& s) {
 const uint8_t kind=import.thread_model_kind;
 const auto refuse=[&](unsigned cause) {
  ThreadModelCountAdd(kind,cause);
  if(cause!=ThreadCauseEligible && !thread_model_count.named[cause].exchange(true,std::memory_order_relaxed))
   std::fprintf(stderr,"THREAD_MODEL_REFUSED cause=%s fn=%s\n",kThreadCause[cause],import.dbg_name.c_str());
  return false;
 };
 if(!HleLeafAdmit(import)) return refuse(ThreadCauseAdmit);
 const bool effect=thread_model_config.on && !thread_model_config.check;
 switch(kind) {
  case ThreadKindYield:
   if(!effect) return refuse(ThreadCauseEligible);
   Libs::LibKernel::PthreadYield();
   s.gregs[REG_RAX]=0;
   break;
  case ThreadKindLock: case ThreadKindTrylock: case ThreadKindUnlock: {
   uint64_t token=0;
   if(!ThreadModelRead(s.gregs[REG_RDI],&token)) return refuse(ThreadCauseCell);
   const auto op=kind==ThreadKindUnlock ? ThreadMutexOp::Unlock : kind==ThreadKindTrylock ? ThreadMutexOp::Trylock : ThreadMutexOp::Lock;
   uint64_t native=0;
   switch(PthreadMutexDirect(token,op,effect,&native)) {
    case DirectMutex::Served: s.gregs[REG_RAX]=0; break; // OK in LibKernel and Posix alike
    case DirectMutex::Eligible: {
     // CHECK: the guest prefix the full path copies into the native mirror before each call, and back after it.
     if(Common::GuestMemory::Valid(token,256)) {
      const auto host=Common::GuestMemory::HostAddress(token,256);
      if(native && HostRightsHit(host,256) && std::memcmp(reinterpret_cast<const void*>(host),reinterpret_cast<const void*>(native),256)!=0) ThreadModelCountAdd(kind,ThreadCausePrefixDiff);
     }
     return refuse(ThreadCauseEligible);
    }
    case DirectMutex::Suspended: return refuse(ThreadCauseSuspended);
    case DirectMutex::Uncached: return refuse(ThreadCauseUncached);
    case DirectMutex::Busy: return refuse(ThreadCauseBusy);
    case DirectMutex::UnlockError: return refuse(ThreadCauseUnlockError);
   }
   break;
  }
  case ThreadKindUmtx: {
   // UmtxCall's argument order (SysvCall gp: rdi, rsi, rdx, r10, r8); every other shape stays with it.
   const auto guest=s.gregs[REG_RDI],value=s.gregs[REG_RDX];
   const int operation=int32_t(s.gregs[REG_RSI]);
   if(s.gregs[REG_R10]!=0 || (operation!=2 && operation!=3)) return refuse(ThreadCauseShape);
   if(operation==3) {
    if(!guest || !Common::GuestMemory::Valid(guest,1)) return refuse(ThreadCauseShape);
    // A runtime PRX publication pauses the wait-word polls (PauseGuestWaitWordPolls, bounded): unlike the full path, a
    // wake without E could take the Sync registry and an entry lock during it, so it keeps the full path then.
    if(runtime_module_epoch.load(std::memory_order_acquire)&1) return refuse(ThreadCauseLoader);
    if(!effect) return refuse(ThreadCauseEligible);
    // An error (misaligned address, negative count) wakes nobody: the full path redoes it and stores errno.
    if(Libs::LibKernel::SyncOnAddress::WakeGuest(guest,int32_t(value))!=OK) return refuse(ThreadCauseWakeError);
    s.gregs[REG_RAX]=0;
    break;
   }
   uint64_t timeout_ns=0;
   if(s.gregs[REG_R8]!=0) {
    // Bit 16: a valid nonzero relative timespec read through the memo. Anything else stays with the full path, which
    // validates the timespec before the word (EINVAL, EFAULT, an immediate timeout).
    uint64_t sec=0,nsec=0;
    if(!thread_model_config.host_waits || !ThreadModelRead(s.gregs[REG_R8],&sec) || !ThreadModelRead(s.gregs[REG_R8]+8,&nsec) || int64_t(sec)<0 || nsec>=1000000000 || (sec|nsec)==0) return refuse(ThreadCauseTimeout);
    timeout_ns=sec>=1000000000 ? uint64_t(1000000000)*1000000000 : sec*1000000000+nsec; // capped at about 31 years
   }
   if(first_stop_state.load(std::memory_order_acquire)) return refuse(ThreadCauseStop);
   uint64_t word=0;
   const bool read=ThreadModelRead(guest,&word);
   if(!read || word==value) {
    // Would sleep, or the word is not in the memo: bit 4 sleeps (or compares) on it with the kernel, else full path.
    if(!(timeout_ns ? thread_model_config.host_waits : thread_model_config.waits)) return refuse(read ? ThreadCauseEqual : ThreadCauseCell);
    if(const unsigned cause=ThreadModelWait(import,guest,value,effect,timeout_ns);cause!=ThreadCauseServed) return refuse(cause);
    s.gregs[REG_RAX]=0;
    break;
   }
   if(Libs::LibKernel::PthreadHasAnyPendingSignal(Libs::LibKernel::PthreadSelfOrNull())) return refuse(ThreadCauseSignal);
   if(!effect) return refuse(ThreadCauseEligible);
   s.gregs[REG_RAX]=0;
   break;
  }
  default: return false;
 }
 ThreadModelCountAdd(kind,ThreadCauseServed);
 return true;
}
#endif
