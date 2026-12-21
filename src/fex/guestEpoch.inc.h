// SPDX-License-Identifier: GPL-2.0-only
// Epoch E of the guest VM and of guest thread creation (multi-child mode). Create holds E exclusively from its preflight
// (L0) to its start gate (L3); every non-blocking HLE holds it shared from its dispatch to its guest result; a blocking
// HLE releases it before it waits and takes it back, with no other lock held, before its guest effect; the exit section
// of a child and the effect section of a join hold it shared. E comes first in the lock order: it is never taken while
// any other product lock is held, never recursively, and never held across a wait (except Create's wait for its own
// candidate, which never takes E). Outside a declared runtime PRX publication, past T_diag the waiter names the stall
// (shared_timed_mutex, so no thread has to take the blocked lock to report it) and stops the process. A stall never
// decides anything else: no rollback, no retry.
// libc++ shared_timed_mutex prefers writers: once Create waits, new shared holders wait too (fairness is not promised;
// a starvation is only visible as MULTI_CHILD_EPOCH_STALL).
// retention-ticket exception: acknowledged exclusive init, exact non-NULL SetFlip or named Flexible may await a synchronous neutral CP effect.
// R/G/loader are released by its caller; CP never takes E or guest TLS, and only TRY takes loader->R->G. SetFlip returns CP to ProcessCommands between bounded authority retries.
// The authority remains exclusive through commit/rollback; poison stops before rendezvous RAII can resume guests.
#if defined(KYTY_FEX_GUEST)
constexpr auto kDiag=Libs::LibKernel::Memory::GuestStallLimit;
// One timed attempt on E. A waiting writer keeps new readers out for the whole attempt, so it stays short.
constexpr auto kEpochSlice=std::chrono::seconds(2);
constexpr uint64_t kChildPlaces=128;
#include "epochSlots.inc.h"
// Thread model bit 2: per-thread reader slots; otherwise the libc++ shared_timed_mutex, unchanged.
EpochLock vm_epoch;
// Odd from runtime PRX rendezvous admission through final release. A sequence change resets diagnostics even if
// an entire publication started and finished during one timed E acquisition.
std::atomic<uint64_t> runtime_module_epoch{0};
struct EpochStallClock {
 uint64_t runtime_epoch=runtime_module_epoch.load(std::memory_order_acquire);
 const std::chrono::steady_clock::time_point start=std::chrono::steady_clock::now();
 std::chrono::steady_clock::time_point deadline=start+kDiag;
 bool Expired() {
  const auto current=runtime_module_epoch.load(std::memory_order_acquire);
  const auto now=std::chrono::steady_clock::now();
  if(current!=runtime_epoch || (current&1)) deadline=now+kDiag;
  runtime_epoch=current;
  return now>=deadline;
 }
 void Pause() const {
  if(runtime_epoch&1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  else std::this_thread::yield();
 }
};
// Reservation outlives the physical exclusive hold while the owner executes the qualified module init.
std::timed_mutex retained_init_mutex;
RendezvousExclusive* retained_init_guest=nullptr;
// Mirror of retained_init_guest != nullptr, stored after each write under retained_init_mutex and E exclusive.
std::atomic<bool> retained_init_set{false};
bool retained_releasing=false;
bool RetainedInitOwner(const RendezvousExclusive& r) {
 return g && g==principal_guest && !g->child && g->initialized && g==r.retained_state && g->ctx && g->thread && g->thread->CTX==g->ctx.get() && g->thread->CurrentFrame && g->thread->CurrentFrame->Thread==g->thread && g->rendezvous_guest.get()==rendezvous_current && rendezvous_current && rendezvous_current->context==g->ctx.get() && rendezvous_current->thread==g->thread && pthread_equal(g->guest_thread,pthread_self()) && pthread_equal(rendezvous_current->native,pthread_self()) && rendezvous_current->token==r.retained_token && rendezvous_current->incarnation==r.retained_incarnation && pthread_equal(pthread_self(),r.retained_native) && g->thread && g->thread->CurrentFrame==r.retained_frame && g->call_depth>=r.retained_depth;
}
bool RetainedInitAllows(bool exclusive,bool owner_return=false,std::chrono::steady_clock::time_point until=std::chrono::steady_clock::time_point::max()) {
 // hle_fastpath_on: no reservation is the locked answer for a null retained_init_guest; a set mirror takes the lock.
 if(hle_fastpath_on && !retained_init_set.load(std::memory_order_acquire)) return !owner_return;
 std::unique_lock lock(retained_init_mutex,std::defer_lock);
 if(until==std::chrono::steady_clock::time_point::max()) lock.lock();
 else if(!lock.try_lock_until(until)) return false;
 auto* r=retained_init_guest;
 if(!r) return !owner_return;
 if(RetainedInitOwner(*r)) {
  if(exclusive && !owner_return) _exit(77); // This init has no recursive rendezvous or creation.
  return true;
 }
 if(exclusive || !retained_releasing || !rendezvous_current) return false;
 return std::any_of(r->members.begin(),r->members.end(),[](const auto& m) { return m.participant.get()==rendezvous_current && m.token==rendezvous_current->token && m.incarnation==rendezvous_current->incarnation; });
}
bool RetainedInitNeutralFree() {
 std::unique_lock lock(retained_init_mutex,std::try_to_lock);
 return lock.owns_lock() && !retained_init_guest;
}

// Witness only (leaf lock, never held while acquiring anything): the active shared holders and the exclusive holder.
std::timed_mutex epoch_holders;
// One shared hold: tid, HLE number, HLE running when E was taken (null outside an HLE), lock phase, steady ns at acquisition.
struct EpochSharedHolder { uint64_t first,second; const char* name; const char* phase; int64_t since_ns; };
std::vector<EpochSharedHolder> epoch_shared_guest;
uint64_t epoch_writer_tid=0,epoch_writer_hle=0,epoch_writer_gen=0;
std::atomic<uint64_t> epoch_cp_writer {0}; // Neutral CP diagnostics must not add a leaf-mutex wait to capture cleanup.
std::atomic<const char*> epoch_cp_writer_hle {nullptr}; // its dispatched HLE (null on the CP thread), diagnostics only
// Per thread: the HLE call attributed at dispatch before E (tid is PthreadCurrentToken()), the dispatch depth that owns
// or inherits the shared epoch, whether the outermost hold is temporarily released by a blocking wait, and exclusivity.
thread_local uint64_t call_hle_guest=0;
thread_local unsigned epoch_depth_guest=0;
thread_local bool epoch_released_guest=false,epoch_exclusive_guest=false;
// Thread model bit 8: this host thread holds E shared as a GpuCodeAuthority reader. It counts as holding E
// for itself (EpochHeldBySelf, nested rendezvous, CP snapshot), exactly as the exclusive authority did, so no nested
// E or registry try can succeed or self-deadlock under it.
thread_local bool cp_reader_held=false;
// Set by GpuCodeAuthority::TryAcquire around its rendezvous: the E writer census class (cp_auth or vm_auth).
thread_local bool authority_attempt=false;
// An authority that changes the VM or an alias (unmap, reserve fixed, guard restore, AvPlayer texture) keeps E exclusive
// and the rendezvous under bit 8 on any thread: SetFlipMemoryEffectGuest and DirectGuardEffect run it on the CP.
thread_local unsigned authority_stop_world=0;
struct AuthorityStopWorld {
 AuthorityStopWorld() { ++authority_stop_world; }
 ~AuthorityStopWorld() { --authority_stop_world; }
 AuthorityStopWorld(const AuthorityStopWorld&)=delete;
 AuthorityStopWorld& operator=(const AuthorityStopWorld&)=delete;
};
thread_local const char* call_name=nullptr; // service of the top-level HLE holding the dispatch epoch
// hle_fastpath_on: shared holds of this thread, instead of entries of the global witness epoch_shared_guest (whose
// functional readers only ask whether the calling thread holds E). The witness then lists no shared holder.
thread_local unsigned epoch_shared_self=0;
int64_t EpochNowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// The dispatch names its HLE in active_hle_name before it takes E and clears it on return (call_name is set after
// E and never cleared). Null: no HLE in flight (watch service, lifecycle section).
const char* EpochHolderName() { return rendezvous_current ? rendezvous_current->active_hle_name.load(std::memory_order_acquire) : nullptr; }
#if defined(KYTY_FEX_TEST_HOOKS)
// Fixtures only: after the stall STOP line, keep waiting instead of ending the process. The detection and the named line
// are the product's; the hook replaces only the process termination, never a decision.
bool stall_continue=false;
void (*epoch_hook)(unsigned point,uint64_t a,uint64_t b)=nullptr;
#endif
// Rendezvous fixture points use the same hook. 8 Run before its E barrier, 9 Run returned under E shared,
// 10 finished child before exit E, 11 snapshot complete under E exclusive with registry released,
// 12 guest intention published and E released, 13 FEX destroyed with TLS participant cleared.
// Test points, called with no product lock held except as noted: 0 dispatch entered (before E), 1 shared epoch acquired at
// dispatch (E shared only), 2 Create about to request E exclusively (nothing held), 3 Create in P2 (E exclusive only),
// 4 exit section done (nothing held), 5 retired child before its FEX destruction (nothing held), 6 poll of a
// CondWait (E released, cond mutex held: the hook must not take a product lock), 7 rollback candidate abandoned (E exclusive only).
void EpochPoint([[maybe_unused]] unsigned point,[[maybe_unused]] uint64_t a,[[maybe_unused]] uint64_t b) {
#if defined(KYTY_FEX_TEST_HOOKS)
 if(epoch_hook) epoch_hook(point,a,b);
#endif
}
// The signal sees only its owner's immutable FEX pointers. Snapshots retain the participant, never a borrowed State.
struct RendezvousSignalMask {
 sigset_t previous {};
 explicit RendezvousSignalMask() {
  sigset_t mask;
  if(sigemptyset(&mask)!=0 || sigaddset(&mask,kRendezvousSignal)!=0 || pthread_sigmask(SIG_BLOCK,&mask,&previous)!=0) _exit(74);
 }
 ~RendezvousSignalMask() { if(pthread_sigmask(SIG_SETMASK,&previous,nullptr)!=0) _exit(74); }
 RendezvousSignalMask(const RendezvousSignalMask&)=delete;
 RendezvousSignalMask& operator=(const RendezvousSignalMask&)=delete;
};
void RendezvousPhaseSet(RendezvousPhase phase) {
 if(auto* p=rendezvous_current; p && p->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Finished)) p->phase.store(uint64_t(phase),std::memory_order_release);
}
bool SampleParkedJitBlock(const RendezvousParticipant& p,uint64_t pc,uint64_t& guest,uint64_t& size) {
 using Backend=FEXCore::CPU::CPUBackend;
 const auto in_buffer=[&](uint64_t address) { return p.context->IsAddressInCodeBuffer(p.thread,address); };
 const auto begin=p.thread->CurrentFrame->State.InlineJITBlockHeader;
 if(!begin || pc<begin || begin%alignof(Backend::JITCodeHeader) || !in_buffer(begin) || !in_buffer(begin+sizeof(Backend::JITCodeHeader)-1)) return false;
 const auto tail_addr=begin+reinterpret_cast<const Backend::JITCodeHeader*>(begin)->OffsetToBlockTail;
 // A signal at the next block's entry can still see the previous header. Wait for a sample inside the block.
 if(pc>=tail_addr || tail_addr%alignof(Backend::JITCodeTail) || !in_buffer(tail_addr) || !in_buffer(tail_addr+sizeof(Backend::JITCodeTail)-1)) return false;
 const auto& tail=*reinterpret_cast<const Backend::JITCodeTail*>(tail_addr);
 if(tail.Size<tail_addr-begin+sizeof(tail)) return false;
 guest=tail.RIP;
 size=std::max<size_t>(tail.GuestSize,1); // FEX records a zero-byte block when the entry itself cannot be fetched.
 if(!Common::GuestMemory::Valid(guest,size)) return false;
 // FEX checks bytes up to MAX_INST_SIZE (15) via ReadByte, then up to two unchecked ReadData fields (8 bytes each),
 // so the last decoded instruction may probe 30 bytes past its start, including a refused fetch with GuestSize 0.
 size+=30;
 return true;
}
// Acks a pending request for this thread, interrupted at host pc in its JIT code, and stays parked until the release.
// fault_wait: from the fault handler while it waits for a GPU scope (RetryGuestGpuScopeFault). The faulting access has not
// run, the signal frame holds the guest state and no E, ranked lock or memory guard is held (its admission); the access
// retries after the release. Without it, a CP that opened the scope and waits for this ack would only time out.
bool RendezvousAck(uint64_t pc,bool fault_wait) {
 auto* p=rendezvous_current;
 if(p && p->available.load(std::memory_order_acquire) && p->phase.load(std::memory_order_acquire)==uint64_t(RendezvousPhase::Guest)) {
  auto generation=p->request.load(std::memory_order_acquire);
  if(generation && !(generation & kRendezvousClaim) && p->request_incarnation.load(std::memory_order_relaxed)==p->incarnation && p->token && (fault_wait || !g_in_fault) && ARMEmitter::Buffer::ScopedCodeWrite::CurrentDepth()==0 && p->thread->CurrentFrame->State.DeferredSignalRefCount.Load()==0 && p->context->IsAddressInCodeBuffer(p->thread,pc)) {
   const bool sample=p->code_sample_request.load(std::memory_order_relaxed)==generation;
   uint64_t guest=0,size=0;
   if((!sample || !g->exec_query_refused.load(std::memory_order_relaxed) || SampleParkedJitBlock(*p,pc,guest,size)) &&
      p->request.compare_exchange_strong(generation,generation|kRendezvousClaim,std::memory_order_acq_rel)) {
    if(sample) { p->parked_code_guest=guest; p->parked_code_size=size; }
    p->ack.store(generation,std::memory_order_release);
    while(p->release.load(std::memory_order_acquire)!=generation) __asm__ volatile("yield" ::: "memory");
    p->departed.store(generation,std::memory_order_release);
    return true;
   }
  }
 }
 return false;
}
void RendezvousHandler(int, siginfo_t*,void* context) {
 const int saved_errno=errno;
 if(auto* p=rendezvous_current) p->deliveries.fetch_add(1,std::memory_order_relaxed);
 (void)RendezvousAck(static_cast<ucontext_t*>(context)->uc_mcontext->__ss.__pc,false);
 errno=saved_errno;
}
bool RendezvousSignalOwned() {
 struct sigaction action {};
 return sigaction(kRendezvousSignal,nullptr,&action)==0 && (action.sa_flags & SA_SIGINFO) && action.sa_sigaction==RendezvousHandler;
}
bool InstallRendezvousSignal() {
 static std::once_flag once;
 static bool installed=false;
 std::call_once(once,[] {
  struct sigaction previous {},action {};
  if(sigaction(kRendezvousSignal,nullptr,&previous)!=0 || previous.sa_handler!=SIG_DFL) return;
  action.sa_sigaction=RendezvousHandler; action.sa_flags=SA_SIGINFO|SA_ONSTACK;
  if(sigemptyset(&action.sa_mask)!=0 || sigaddset(&action.sa_mask,kRendezvousSignal)!=0) return;
  installed=sigaction(kRendezvousSignal,&action,nullptr)==0;
 });
 return installed && RendezvousSignalOwned();
}
bool PublishRendezvousParticipant() {
 auto p=std::make_shared<RendezvousParticipant>();
 for(auto* value:{&p->available,&p->phase,&p->request,&p->request_incarnation,&p->ack,&p->release,&p->departed,&p->deliveries,&p->wait_release_hle,&p->sema_release_hle,&p->code_sample_request,&p->pending_exception_mask,&p->active_hle_seq}) if(!value->is_lock_free()) return false;
 if(!p->active_hle_name.is_lock_free()) return false;
 if(!rendezvous_incarnation.is_lock_free()) return false;
 p->token=PthreadCurrentToken(); p->incarnation=rendezvous_incarnation.fetch_add(1)+1;
 if(!p->incarnation || !g->ctx->ConfigureCodeBufferSignalMask(g->thread,kRendezvousSignal)) return false;
 p->native=pthread_self(); p->context=g->ctx.get(); p->thread=g->thread;
 (void)p->context->IsAddressInCodeBuffer(p->thread,0);
 g->rendezvous_guest=std::move(p); rendezvous_current=g->rendezvous_guest.get();
 rendezvous_current->available.store(1,std::memory_order_release);
 return true;
}
std::string EpochHolders() {
 const auto now=EpochNowNs();
 std::lock_guard lock(epoch_holders);
 char text[192]; std::string out;
 if(epoch_writer_tid!=0) { snprintf(text,sizeof(text),"tx=%llx:%llu:%llu",(unsigned long long)epoch_writer_tid,(unsigned long long)epoch_writer_hle,(unsigned long long)epoch_writer_gen); out=text; }
 if(const auto cp=epoch_cp_writer.load(std::memory_order_acquire)) { snprintf(text,sizeof(text),"%scp=%llx",out.empty() ? "" : ",",(unsigned long long)cp);out+=text; }
 if(const auto* hle=epoch_cp_writer_hle.load(std::memory_order_acquire)) { out+=":";out+=hle; }
 if(hle_fastpath_on) { out+=out.empty() ? "" : ","; out+="shared=unwitnessed"; }
 for(const auto& h:epoch_shared_guest) { snprintf(text,sizeof(text),"%scall=%llx:%llu:%s:%s:%lldms",out.empty() ? "" : ",",(unsigned long long)h.first,(unsigned long long)h.second,h.name ? h.name : "-",h.phase ? h.phase : "-",(long long)((now-h.since_ns)/1000000)); out+=text; }
 return out.empty() ? "none" : out;
}
// Class c stop: a lifecycle or wait stall, never attached to an HLE call (no stop halt, which would name the last HLE).
void StallGuest(const char* code,const char* phase,uint64_t token,uint64_t gen,const char* waited) {
 Trace("STOP %s class=c phase=%s token=%llx gen=%llu waited=%s holders=%s set_flip_cp=%s",code,phase,(unsigned long long)token,(unsigned long long)gen,waited,EpochHolders().c_str(),Libs::LibKernel::Memory::g_set_flip_cp_phase.load(std::memory_order_acquire));
#if defined(KYTY_FEX_TEST_HOOKS)
 if(stall_continue) { return; }
#endif
 Trace("STALL_EXIT code=%s",code);
 _exit(10);
}
void EpochLockShared(const char* phase,uint64_t token,uint64_t gen) {
#if defined(KYTY_FEX_TEST_HOOKS)
 LockOrderCheck(0,"epoch_shared");
#endif
 RendezvousPhaseSet(RendezvousPhase::Parked);
 bool reported=false;
 EpochStallClock stall;
 for(;;) {
  if(!RetainedInitAllows(false)) {
   if(!reported && stall.Expired()) { StallGuest("EPOCH_STALL",phase,token,gen,"retained_init"); reported=true; }
   stall.Pause(); continue;
  }
  if(!vm_epoch.try_lock_shared_for(kEpochSlice)) { if(!reported && stall.Expired()) { StallGuest("EPOCH_STALL",phase,token,gen,"E_shared"); reported=true; } continue; }
  if(RetainedInitAllows(false)) break;
  vm_epoch.unlock_shared();
 }
 std::shared_lock epoch(vm_epoch,std::adopt_lock);
 if(hle_fastpath_on) ++epoch_shared_self;
 else {
  const EpochSharedHolder holder{PthreadCurrentToken(),call_hle_guest,EpochHolderName(),phase,EpochNowNs()};
 std::lock_guard lock(epoch_holders); epoch_shared_guest.push_back(holder);
 }
 RendezvousPhaseSet(RendezvousPhase::Native);
 epoch.release();
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks|=1u;
#endif
}
void EpochUnlockShared(uint64_t owner=PthreadCurrentToken()) {
 if(hle_fastpath_on) {
  if(epoch_shared_self==0) { Trace("STOP EPOCH_SHARED_UNDERFLOW owner=%llx",(unsigned long long)owner); _exit(10); }
  --epoch_shared_self;
#if defined(KYTY_FEX_TEST_HOOKS)
  lock_ranks&=~1u;
#endif
  vm_epoch.unlock_shared();
   return;
 }
 bool witnessed=false;
 EpochSharedHolder left{};
 {
  std::lock_guard lock(epoch_holders);
  const auto found=std::find_if(epoch_shared_guest.begin(),epoch_shared_guest.end(),[&](const auto& h) { return h.first==owner && h.second==call_hle_guest; });
  if(found!=epoch_shared_guest.end()) { epoch_shared_guest.erase(found); witnessed=true; }
  else if(const auto other=std::find_if(epoch_shared_guest.begin(),epoch_shared_guest.end(),[&](const auto& h) { return h.first==owner; });other!=epoch_shared_guest.end()) left=*other;
 }
 // Diagnostics only (the lock is released below): the entry left behind (left_*) keeps naming a holder that may no longer hold E.
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks&=~1u;
#endif
 vm_epoch.unlock_shared();
}
bool EpochLockExclusive(uint64_t gen,std::chrono::steady_clock::time_point until=std::chrono::steady_clock::time_point::max(),bool owner_return=false) {
 RendezvousPhaseSet(RendezvousPhase::Parked);
 EpochPoint(2,PthreadCurrentToken(),call_hle_guest);
#if defined(KYTY_FEX_TEST_HOOKS)
 LockOrderCheck(0,"epoch_exclusive");
#endif
 bool reported=false;
 EpochStallClock stall;
 while(true) {
  const auto now=std::chrono::steady_clock::now();
  if(now>=until) return false;
  if(!RetainedInitAllows(true,owner_return,until)) {
   if(until==std::chrono::steady_clock::time_point::max() && !reported && stall.Expired()) { StallGuest("EPOCH_STALL","L0",PthreadCurrentToken(),gen,"retained_init"); reported=true; }
   stall.Pause(); continue;
  }
  if(vm_epoch.try_lock_until(std::min(until,now+kEpochSlice))) {
   if(RetainedInitAllows(true,owner_return,until)) break;
   vm_epoch.unlock(); continue;
  }
  if(until!=std::chrono::steady_clock::time_point::max()) continue;
  if(!reported && stall.Expired()) { StallGuest("EPOCH_STALL","L0",PthreadCurrentToken(),gen,"E_exclusive"); reported=true; }
 }
 {
  std::unique_lock lock(epoch_holders,std::defer_lock);
  if(until==std::chrono::steady_clock::time_point::max()) lock.lock();
  else if(!lock.try_lock_until(until) || std::chrono::steady_clock::now()>=until) { vm_epoch.unlock(); return false; }
  epoch_writer_tid=PthreadCurrentToken(); epoch_writer_hle=call_hle_guest; epoch_writer_gen=gen;
 }
 RendezvousPhaseSet(RendezvousPhase::Native);
 epoch_exclusive_guest=true;
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks|=1u;
#endif
 return true;
}
void EpochUnlockExclusive(RendezvousPhase phase=RendezvousPhase::Guest) {
 RendezvousPhaseSet(phase);
 { std::lock_guard lock(epoch_holders); epoch_writer_tid=epoch_writer_hle=epoch_writer_gen=0; }
 epoch_exclusive_guest=false;
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks&=~1u;
#endif
 vm_epoch.unlock();
}
// Whether this thread holds E (exclusive, or shared by a dispatch or a lifecycle section): an exclusive request would wait
// on itself. A blocking HLE that released E is not a holder.
std::optional<bool> EpochHeldBySelf(std::chrono::steady_clock::time_point until) {
 if(epoch_exclusive_guest || cp_reader_held) return true;
 if(hle_fastpath_on) return epoch_shared_self!=0;
 const auto self=PthreadCurrentToken();
 std::unique_lock lock(epoch_holders,std::defer_lock);
 if(until==std::chrono::steady_clock::time_point::max()) lock.lock();
 else if(!lock.try_lock_until(until)) return std::nullopt;
 return std::any_of(epoch_shared_guest.begin(),epoch_shared_guest.end(),[&](const auto& h) { return h.first==self; });
}
bool EpochHeldBySelf() { return *EpochHeldBySelf(std::chrono::steady_clock::time_point::max()); }
struct EpochExclusive {
 // E writer census: Create's exclusive E (class create).
 int64_t writer_since=0;
 explicit EpochExclusive(uint64_t gen) { const auto start=epoch_writer_census.Now(); EpochLockExclusive(gen); writer_since=epoch_writer_census.Attempted(CensusWriterCreate,start,true); }
 ~EpochExclusive() { epoch_writer_census.Released(CensusWriterCreate,writer_since); EpochUnlockExclusive(); }
 EpochExclusive(const EpochExclusive&)=delete;
 EpochExclusive& operator=(const EpochExclusive&)=delete;
};
// Shared hold of a lifecycle section outside any HLE (exit section, nothing held on entry).
struct EpochSection {
 const uint64_t owner=PthreadCurrentToken();
 EpochSection(const char* phase,uint64_t token,uint64_t gen) { EpochLockShared(phase,token,gen); }
 ~EpochSection() { EpochUnlockShared(owner); }
 EpochSection(const EpochSection&)=delete;
 EpochSection& operator=(const EpochSection&)=delete;
};
// HLE whose implementation may wait for another guest thread. A nested dispatch (a guest callback run
// from inside an HLE, i.e. pthread_once) inherits the outer shared hold; it may neither wait nor create.
bool BlockingHle(const std::string& name) {
 if(name=="LibNet::NetSocket" || name=="LibNet::NetSetsockopt" || name=="LibNet::NetSocketClose") return true;
 if(name=="::Libs::SaveData::SaveDataMount3" || name=="::Libs::SaveData::SaveDataSetParam") return true;
 if(name=="FileSystem::KernelUnlink" || name=="::Libs::SaveData::SaveDataCommit" || name=="::Libs::SaveData::SaveDataUmount2") return true;
 if(name=="FileSystem::KernelPwrite" || name=="FileSystem::KernelRename") return true;
 if(name=="FileSystem::KernelRmdir" || name=="FileSystem::KernelTruncate" || name=="FileSystem::KernelFtruncate" || name=="Posix::ftruncate") return true;
 if(name=="FileSystem::KernelWrite" || name=="LibKernel::KernelNanosleep" || name=="nanosleep" ||
    name=="AudioOut::AudioOutOpen" || name=="AudioOut::AudioOutClose" ||
    name=="AudioOut::AudioOutOutput" || name=="AudioOut::AudioOutOutputs") return true;
 if(name=="AudioOut2::AudioOut2PortDestroy" || name=="AvPlayer::AvPlayerAddSourceEx") return true;
 if(name=="EventQueue::KernelAddUserEventEdge") return true;
 const auto sep=name.find("::"); const std::string service=sep==std::string::npos ? name : name.substr(sep+2);
 static const char* const blocking[]={"PthreadJoin","pthread_join","pthread_once","PthreadMutexLock","PthreadMutexTimedlock","pthread_mutex_lock","pthread_mutex_timedlock","PthreadCondWait","PthreadCondTimedwait","PthreadCondTimedwaitAbs","pthread_cond_wait","pthread_cond_timedwait","PthreadRwlockRdlock","PthreadRwlockWrlock","PthreadRwlockTimedrdlock","PthreadRwlockTimedwrlock","pthread_rwlock_rdlock","pthread_rwlock_wrlock","pthread_rwlock_timedrdlock","pthread_rwlock_timedwrlock","UmtxOp","KernelWaitSema","KernelDeleteSema","KernelWaitEventFlag","KernelDeleteEventFlag","KernelRaiseException","WaitCommandBuffer","KernelUsleep","KernelSleep","KernelWaitEqueue","AudioOut2ContextCreate","AudioOut2PortCreate"};
 if(name=="Gen5::AgcSuspendPoint" || name=="VideoOut::VideoOutGetVblankStatus") return true;
 if(service=="AudioOut2PortGetState" || service=="AudioOut2UserCreate" || service=="AudioOut2PortSetAttributes" || service=="AudioOut2ContextAdvance" || service=="AudioOut2ContextPush" || service=="AudioOut2ContextGetQueueLevel") return true;
 if(name=="EventQueue::KernelTriggerUserEvent") return true;
 for(const char* b:blocking) if(service==b) return true;
#if defined(KYTY_FEX_GUEST)
 if(SemaphoreSignature(name)!=nullptr && (service.find("wait")!=std::string::npos || service.find("Wait")!=std::string::npos)) return true;
#endif
 return false;
}
// Dispatch hold: the call is attributed (tid, hle) before E. Create takes E exclusively in its own path; any other
// top-level HLE takes it shared until the end of its dispatch; a nested dispatch inherits it. Fiber instead borrows its
// acknowledged exclusive rendezvous, so its own dispatch never acquires or releases a shared hold.
struct EpochDispatch {
 bool top=false,nested=false,callback_hold=false;
 explicit EpochDispatch(bool create,uint64_t hle,bool rendezvous=false) {
  if(rendezvous) {
   if(!epoch_exclusive_guest || epoch_depth_guest!=0) { Trace("STOP RENDEZVOUS_NESTED_EPOCH"); _exit(10); }
   call_hle_guest=hle;
   return;
  }
  if(epoch_depth_guest!=0 || epoch_exclusive_guest) {
   nested=true; ++epoch_depth_guest;
   if(epoch_released_guest && !epoch_exclusive_guest) { EpochLockShared("callback-dispatch",PthreadCurrentToken(),0); epoch_released_guest=false; callback_hold=true; }
   return;
  }
  call_hle_guest=hle;
  EpochPoint(0,PthreadCurrentToken(),hle);
  if(create) return;
  EpochLockShared("dispatch",PthreadCurrentToken(),0); top=true; epoch_depth_guest=1; epoch_released_guest=false;
  EpochPoint(1,PthreadCurrentToken(),hle);
 }
 ~EpochDispatch() {
  if(nested) {
   if(callback_hold) { RendezvousPhaseSet(RendezvousPhase::Guest); EpochUnlockShared(); epoch_released_guest=true; }
   --epoch_depth_guest; return;
  }
  if(!top) return;
  if(!epoch_released_guest) { RendezvousPhaseSet(RendezvousPhase::Guest); EpochUnlockShared(); }
  epoch_released_guest=false; epoch_depth_guest=0;
 }
 EpochDispatch(const EpochDispatch&)=delete;
 EpochDispatch& operator=(const EpochDispatch&)=delete;
};
struct RendezvousRun {
 bool inherited=false,held=false;
 RendezvousRun() {
  EpochPoint(8,PthreadCurrentToken(),0);
  if(epoch_exclusive_guest) { Trace("STOP RENDEZVOUS_NESTED_EXCLUSIVE"); _exit(10); }
  inherited=epoch_depth_guest!=0 && !epoch_released_guest;
  if(!inherited) EpochLockShared("Run-before-state",PthreadCurrentToken(),0);
  held=true;
 }
 void EnterGuest() {
  RendezvousPhaseSet(RendezvousPhase::Guest);
  EpochUnlockShared(); held=false;
  if(inherited) epoch_released_guest=true;
 }
 void Returned() {
  EpochLockShared("Run-return",PthreadCurrentToken(),0); held=true;
  if(inherited) epoch_released_guest=false;
 }
 ~RendezvousRun() {
  if(held && !inherited) { RendezvousPhaseSet(RendezvousPhase::Parked); EpochUnlockShared(); }
 }
 RendezvousRun(const RendezvousRun&)=delete;
 RendezvousRun& operator=(const RendezvousRun&)=delete;
};
#endif
