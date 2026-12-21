// SPDX-License-Identifier: GPL-2.0-only
// Included by fexGuest.cpp: state/compiler/code buffers belong to one native pthread.
namespace {
struct Child : std::enable_shared_from_this<Child> {
 std::unique_ptr<State> state;
 Libs::LibKernel::PthreadAttr attr=nullptr;
 pthread_t native=nullptr;
 uint64_t token=0,entry=0,arg=0,stack=0,result=0,mapping=0,mapping_size=0;
 size_t stack_size=0;
 bool owns_stack=false,flexible_stack=false,ready=false,initialized=false,start=false,abandon=false,finished=false,claimed=false;
#if defined(KYTY_FEX_GUEST)
 bool quiescent_guest=false,exiting_guest=false;
 uint64_t fs_guest=0,gs_guest=0;
#endif
#if defined(KYTY_FEX_GUEST)
 bool second_guest=false;
 unsigned fault_guest=0;
 uint64_t context_identity=0,creation_generation=0;
#endif
#if defined(KYTY_FEX_GUEST)
 // Published members only (never the candidate before P4): retired_guest is set in the exit section under E and the
 // registry; from then on no creation reads its FEX pointers and it contributes only its stack (child-stack) and its place.
 bool usable_guest=false,retired_guest=false,detached_guest=false;
#endif
 sigset_t caller_mask {};
 std::mutex mutex;
 std::condition_variable cv;
};
std::unordered_map<uint64_t,std::shared_ptr<Child>> children;
#if defined(KYTY_FEX_GUEST)
std::shared_ptr<Child> pending_child;
// Mirror of pending_child != nullptr, stored after each write (all under child_registry_mutex), for the lock-free
// read of PendingOperationGuest (hle_fastpath_on).
std::atomic<bool> pending_child_set{false};
std::condition_variable pending_cv;
uint64_t creation_generation=0;
#endif
#if defined(KYTY_FEX_GUEST)
void PublishMappingGeneration(uint64_t before) {
 const auto generation=Libs::LibKernel::Memory::VmGeneration();
 if(generation==before || !principal_guest) return;
 principal_guest->vm_generation_guest=generation;
 for(const auto& [id,child]:children) if(!child->retired_guest) child->state->vm_generation_guest=generation;
}
#endif
#if defined(KYTY_FEX_GUEST)
// wait-output: a Wait output retained from its admission to the last copy of the same call (survives dequeue, Cancel, Delete and
// removal of the object); creation-cell: the two cells of the open creation. Both under child_registry_mutex, never under the mutex
// of a semaphore object.
struct RetainedOutputGuest { uint64_t address,tid,hle,size; };
std::vector<RetainedOutputGuest> retained_outputs_guest;
struct CreateCell { uint64_t address,size,tid,hle; const char* resource; };
std::vector<CreateCell> create_cells_guest;
#if defined(KYTY_FEX_TEST_HOOKS)
std::mutex retired_hold_mutex;
std::condition_variable retired_hold_cv;
uint64_t retired_hold_token=0;
bool retired_held=false;
std::atomic<unsigned> ready_delay_ms{0};
std::atomic<uint64_t> retired_fex_reads{0};
std::mutex misclassified_mutex;
std::string misclassified_name;
#endif
#endif
#if defined(KYTY_FEX_GUEST)
const char* RendezvousExclusive::Acquire(bool neutral_cp,std::chrono::steady_clock::time_point until,bool sample_active_code,[[maybe_unused]] bool loader_install) {
  const auto refuse_retry=[&](const char* site,const char* error) { if(neutral_cp) Libs::LibKernel::Memory::GpuCodeRefuse(site,"guard_failed,none,none,none,none,none,none,none,none,none",{1},error,nullptr,Libs::LibKernel::Memory::DirectCpuStatus::RetryAuthority);return error; };
  // E writer census: one E writer episode per call, by class (refused when it returns an error).
  struct Census {
   RendezvousExclusive& r; unsigned kind; int64_t start; bool ok=false;
   ~Census() { const auto since=epoch_writer_census.Attempted(kind,start,ok); if(ok) { r.census_kind=kind; r.census_since=since; } }
  } writer_census_scope{*this,!neutral_cp ? unsigned(CensusWriterRendezvous) : !authority_attempt ? unsigned(CensusWriterNeutral) : g==nullptr && !authority_stop_world ? unsigned(CensusWriterCpAuth) : unsigned(CensusWriterVmAuth),epoch_writer_census.Now()};
  // cp_reader_held: this host thread holds E shared as a bit 8 authority, so it holds E, as before.
  if(held || epoch_depth_guest!=0 || epoch_exclusive_guest || cp_reader_held) return "RENDEZVOUS_NESTED_EPOCH";
  if(!neutral_cp) {
   const auto self_holds_epoch=EpochHeldBySelf(until);
   if(!self_holds_epoch) return "LOADER_LIVE_DEADLINE";
   if(*self_holds_epoch) return "RENDEZVOUS_NESTED_EPOCH";
  }
  if(!RendezvousSignalOwned()) return "RENDEZVOUS_SIGNAL_UNAVAILABLE";
  if(rendezvous_current) previous_phase=rendezvous_current->phase.load(std::memory_order_acquire);
  if(neutral_cp) {
   if(!RetainedInitNeutralFree()) return refuse_retry("authority.retry.epoch_retained_entry","EPOCH_BUSY");
   // hle_fastpath_on: the witness below lists no shared holder (no participant limit); self comes from this thread.
   if(hle_fastpath_on && epoch_shared_self) return "RENDEZVOUS_NESTED_EPOCH";
   { std::unique_lock witness(epoch_holders,std::try_to_lock);
    if(!witness.owns_lock()) return refuse_retry("authority.retry.epoch_holders_try","EPOCH_BUSY");
    if(epoch_shared_guest.size()>256) return "PARTICIPANT_LIMIT";
    const auto self=PthreadCurrentToken();
    if(std::any_of(epoch_shared_guest.begin(),epoch_shared_guest.end(),[&](const auto& owner) { return owner.first==self; })) return "RENDEZVOUS_NESTED_EPOCH";
   }
   // A timed writer can stop new shared HLE entries while the current readers drain.
   const auto epoch_deadline=std::min(until,std::chrono::steady_clock::now()+std::chrono::milliseconds(1));
   if(!vm_epoch.try_lock() &&
      (std::chrono::steady_clock::now()>=epoch_deadline || !vm_epoch.try_lock_until(epoch_deadline))) {
    uint64_t witness_ready=0,writer=0,writer_hle=0,writer_gen=0,shared_count=0,reader=0,reader_hle=0,reader_age_us=0;
    const char* reader_name=nullptr;
    const auto now_ns=EpochNowNs();
    std::array<EpochSharedHolder,8> holders{};
    size_t listed=0;
    {
     std::unique_lock witness(epoch_holders,std::try_to_lock);
     if(witness.owns_lock()) {
      witness_ready=1;writer=epoch_writer_tid;writer_hle=epoch_writer_hle;writer_gen=epoch_writer_gen;
      shared_count=epoch_shared_guest.size();
      if(shared_count) {
       const auto& oldest=epoch_shared_guest.front();
       reader=oldest.first;reader_hle=oldest.second;reader_name=oldest.name;reader_age_us=uint64_t(std::max<int64_t>(0,now_ns-oldest.since_ns))/1000;
       for(;listed<holders.size() && listed<epoch_shared_guest.size();++listed) holders[listed]=epoch_shared_guest[listed];
      }
     }
    }
    // Past 1 s, the first eight holders (tid:hle:fn:phase:age_ms) once per episode bound: a stale oldest entry would hide them.
    if(static std::atomic_uint traced{0};reader_age_us>=1000000 && traced.fetch_add(1,std::memory_order_relaxed)<4) {
     char text[1024]; size_t used=0;
     for(size_t i=0;i<listed && used<sizeof(text);++i) {
      const auto& h=holders[i];
      const int n=snprintf(text+used,sizeof(text)-used,"%s%llx:%llu:%s:%s:%lld",i ? "," : "",(unsigned long long)h.first,(unsigned long long)h.second,h.name ? h.name : "-",h.phase ? h.phase : "-",(long long)((now_ns-h.since_ns)/1000000));
      if(n<0) break;
      used+=size_t(n);
     }
     if(!listed) snprintf(text,sizeof(text),"-");
     // Holders stopped right after E usually wait for the memory operation lock (return cell, HlePointer): a try names it.
     const bool vm_op_busy=!Libs::LibKernel::Memory::FiberMemoryGuard(std::try_to_lock).owns_lock();
     uint32_t op_holder=0; uint8_t op_escalating=0;
     Libs::LibKernel::Memory::OperationWitness(op_holder,op_escalating);
    }
    // The oldest holder's HLE name rides in inventory_branch (GUEST_HTILE_EPOCH oldest_shared_fn).
    Libs::LibKernel::Memory::GpuCodeRefuse("authority.retry.epoch_try","guard_failed,witness_ready,writer,writer_hle,writer_gen,cp,shared_count,oldest_shared,oldest_shared_hle,oldest_shared_age_us",
     {1,witness_ready,writer,writer_hle,writer_gen,epoch_cp_writer.load(std::memory_order_acquire),shared_count,reader,reader_hle,reader_age_us},
     "EPOCH_BUSY",reader_name,Libs::LibKernel::Memory::DirectCpuStatus::RetryAuthority);
    return "EPOCH_BUSY";
   }
   if(!RetainedInitNeutralFree()) { vm_epoch.unlock(); return refuse_retry("authority.retry.epoch_retained_after_lock","EPOCH_BUSY"); }
   epoch_cp_writer_hle.store(call_name,std::memory_order_release);
   epoch_cp_writer.store(PthreadCurrentToken(),std::memory_order_release);
   RendezvousPhaseSet(RendezvousPhase::Native);epoch_exclusive_guest=true;
#if defined(KYTY_FEX_TEST_HOOKS)
   lock_ranks|=1u;
#endif
  } else if(!EpochLockExclusive(0,until)) {
   RendezvousPhaseSet(static_cast<RendezvousPhase>(previous_phase));
   return "LOADER_LIVE_DEADLINE";
  }
  deadline=until;
  held=true;neutral_release=neutral_cp;generation=0;
#if defined(KYTY_FEX_GUEST)
  if(loader_install) {
   if(!Libs::LibKernel::SyncOnAddress::PauseGuestWaitWordPolls(until)) return "LOADER_LIVE_DEADLINE";
   pauses_wait_word_polls=true;
  }
#endif
  {
   std::unique_lock registry(child_registry_mutex,std::defer_lock);
   if(neutral_cp) {
    if(!registry.try_lock()) return refuse_retry("authority.retry.rendezvous_registry_try","REGISTRY_BUSY");
    if(children.size()>kChildPlaces || members.capacity()<kChildPlaces+1) return "PARTICIPANT_LIMIT";
   } else if(until==std::chrono::steady_clock::time_point::max()) registry.lock();
   else if(!registry.try_lock_until(until) || std::chrono::steady_clock::now()>=until) return "RENDEZVOUS_REGISTRY_TIMEOUT";
   const auto add=[&](const std::shared_ptr<RendezvousParticipant>& p) {
    if(p && p.get()!=rendezvous_current) members.push_back({p,p->token,p->incarnation});
   };
   if(principal_guest) {
    if(!principal_guest->rendezvous_guest) return "RENDEZVOUS_PARTICIPANT_UNAVAILABLE";
    add(principal_guest->rendezvous_guest);
   }
   for(const auto& [token,child]:children) {
    (void)token;
    if(!child->state || !child->state->rendezvous_guest) return "RENDEZVOUS_PARTICIPANT_UNAVAILABLE";
    add(child->state->rendezvous_guest);
   }
  }
  if(!neutral_cp && std::chrono::steady_clock::now()>=until) return "LOADER_LIVE_DEADLINE";
  generation=++next_generation;
  if(!generation || (generation & kRendezvousClaim)) { Trace("STOP RENDEZVOUS_GENERATION_WRAP"); _exit(10); }
  // A neutral release leaves claimed requests until their signal handler departs. Never overwrite that generation.
  for(const auto& m:members) {
   auto& p=*m.participant;const auto previous=p.request.load(std::memory_order_acquire);
   if(!previous) continue;
   const auto prior=previous & ~kRendezvousClaim;
   if(!(previous & kRendezvousClaim) || p.release.load(std::memory_order_acquire)!=prior) return refuse_retry("authority.retry.prior_request","PRIOR_RELEASE_BUSY");
   if(neutral_cp && p.departed.load(std::memory_order_acquire)!=prior) return refuse_retry("authority.retry.prior_departure","PRIOR_RELEASE_BUSY");
   if(!neutral_cp) {
    const auto release_deadline=std::min(until,std::chrono::steady_clock::now()+kDiag);
    while(p.departed.load(std::memory_order_acquire)!=prior) {
     if(std::chrono::steady_clock::now()>=release_deadline) return "RENDEZVOUS_RELEASE_TIMEOUT";
     std::this_thread::yield();
    }
   }
   p.request.store(0,std::memory_order_release);
  }
  EpochPoint(11,PthreadCurrentToken(),generation);
  if(!neutral_cp && std::chrono::steady_clock::now()>=until) return "LOADER_LIVE_DEADLINE";
  for(const auto& m:members) {
   auto& p=*m.participant;
   if(!m.token || !m.incarnation || p.token!=m.token || p.incarnation!=m.incarnation) return "RENDEZVOUS_IDENTITY";
   p.request_incarnation.store(m.incarnation,std::memory_order_relaxed);
   p.code_sample_request.store(sample_active_code ? generation : 0,std::memory_order_relaxed);
   p.request.store(generation,std::memory_order_release);
  }
  const auto deadline=std::min(until,std::chrono::steady_clock::now()+(neutral_cp ? std::chrono::milliseconds(2) : kDiag));
  auto retry=std::chrono::steady_clock::time_point::min();
  for(;;) {
   bool complete=true;
   const auto now=std::chrono::steady_clock::now();
   for(const auto& m:members) {
    auto& p=*m.participant;
    if(p.ack.load(std::memory_order_acquire)==generation) continue;
    const auto phase=p.phase.load(std::memory_order_acquire);
    if(phase==uint64_t(RendezvousPhase::Finished) || phase==uint64_t(RendezvousPhase::Parked)) {
     auto expected=generation;
     if(p.request.compare_exchange_strong(expected,generation|kRendezvousClaim,std::memory_order_acq_rel)) {
      p.ack.store(generation,std::memory_order_release); p.departed.store(generation,std::memory_order_release); continue;
     }
    }
    complete=false;
    if(now>=retry && p.available.load(std::memory_order_acquire)) {
     const int error=pthread_kill(p.native,kRendezvousSignal);
     if(error!=0 && error!=ESRCH) return "RENDEZVOUS_DELIVERY";
    }
   }
   if(!neutral_cp && until!=std::chrono::steady_clock::time_point::max()) {
    const auto checked_at=std::chrono::steady_clock::now();
    if(checked_at>=until) return "LOADER_LIVE_DEADLINE";
    if(checked_at>=deadline) return "RENDEZVOUS_ACK_TIMEOUT";
   }
   if(complete) { acquired=true; writer_census_scope.ok=true; return nullptr; }
   if(now>=deadline) {
    // Name the first member that did not ack (its HLE rides in inventory_branch): phase 2 is Guest, scope_wait_far a
    // guest address while it waits for a GPU scope in the fault handler.
    if(neutral_cp) {
     uint64_t unacked=0;
     const RendezvousParticipant* first=nullptr;
     for(const auto& m:members) if(m.participant->ack.load(std::memory_order_acquire)!=generation) { ++unacked; if(!first) first=m.participant.get(); }
     if(first) {
      Libs::LibKernel::Memory::GpuCodeRefuse("authority.retry.ack_timeout","guard_failed,member,phase,active_hle_seq,scope_wait_far,deliveries,unacked,members",
       {1,first->token,first->phase.load(std::memory_order_acquire),first->active_hle_seq.load(std::memory_order_relaxed),first->scope_wait_far.load(std::memory_order_acquire),
        first->deliveries.load(std::memory_order_relaxed),unacked,members.size()},
       "RENDEZVOUS_ACK_TIMEOUT",first->active_hle_name.load(std::memory_order_acquire),Libs::LibKernel::Memory::DirectCpuStatus::RetryAuthority);
      return "RENDEZVOUS_ACK_TIMEOUT";
     }
    }
    return refuse_retry("authority.retry.ack_timeout","RENDEZVOUS_ACK_TIMEOUT");
   }
   if(now>=retry) retry=now+std::chrono::milliseconds(1);
   std::this_thread::yield();
  }
 }
const char* RendezvousExclusive::BeginRetainedInit(uint64_t module,bool runtime_module) {
 if(!held || neutral_release || retained_init || !epoch_exclusive_guest || epoch_depth_guest || !module || !generation || generation!=next_generation || !g || !g->running || g->child || g->call_depth!=1 || !g->thread || !g->thread->CurrentFrame || !rendezvous_current || !pthread_equal(pthread_self(),g->guest_thread)) return "LOADER_INIT_RESERVATION_OWNER";
 if(std::chrono::steady_clock::now()>=deadline) return "LOADER_LIVE_DEADLINE";
 for(const auto& m:members) if(!m.participant || m.participant->token!=m.token || m.participant->incarnation!=m.incarnation || m.participant->request.load(std::memory_order_acquire)!=(generation|kRendezvousClaim) || m.participant->ack.load(std::memory_order_acquire)!=generation || m.participant->release.load(std::memory_order_acquire)==generation || (!runtime_module && m.participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Parked))) return "LOADER_INIT_RESERVATION_MEMBER";
 {
  std::lock_guard lock(retained_init_mutex);
  if(retained_init_guest) return "LOADER_INIT_RESERVATION_BUSY";
  retained_module=module;retained_token=PthreadCurrentToken();retained_incarnation=rendezvous_current->incarnation;
  retained_state=g;retained_frame=g->thread->CurrentFrame;retained_native=pthread_self();retained_depth=g->call_depth;
  retained_init=true;retained_complete=false;retained_runtime=runtime_module;retained_releasing=false;retained_init_guest=this;retained_init_set.store(true,std::memory_order_release);
 }
 EpochUnlockExclusive(RendezvousPhase::Native);
 return nullptr;
}
const char* RendezvousExclusive::ReacquireRetainedInit() {
 {
  std::lock_guard lock(retained_init_mutex);
  if(retained_init_guest!=this || !held || !retained_init || retained_complete || !RetainedInitOwner(*this) || g->call_depth!=retained_depth || epoch_depth_guest || epoch_exclusive_guest || generation!=next_generation) return "LOADER_INIT_RETURN_OWNER";
 }
 if(!EpochLockExclusive(generation,deadline,true)) return "LOADER_LIVE_DEADLINE";
 return nullptr;
}
void RendezvousExclusive::CompleteRetainedInit() {
 std::lock_guard lock(retained_init_mutex);
 if(retained_init_guest!=this || !held || !retained_init || retained_complete || !epoch_exclusive_guest || epoch_depth_guest || !RetainedInitOwner(*this) || g->call_depth!=retained_depth || generation!=next_generation) _exit(77);
 retained_complete=true;
}
void RendezvousExclusive::Release() {
  if(!held) return;
  epoch_writer_census.Released(census_kind,census_since); census_since=0;
  if(retained_init) {
   std::lock_guard lock(retained_init_mutex);
   if(retained_init_guest!=this || !retained_complete || !epoch_exclusive_guest || !RetainedInitOwner(*this)) _exit(77);
   retained_releasing=true;
  }
  if(pauses_wait_word_polls) {
   // A released signal handler can return directly to guest code.
   Libs::LibKernel::SyncOnAddress::ResumeGuestWaitWordPolls();
   pauses_wait_word_polls=false;
  }
  for(const auto& m:members) {
   auto& p=*m.participant;
   if(!generation || (p.request.load(std::memory_order_acquire) & ~kRendezvousClaim)!=generation) continue;
   p.release.store(generation,std::memory_order_release); auto expected=generation;
   if(p.request.compare_exchange_strong(expected,0,std::memory_order_acq_rel)) continue;
   if(expected==(generation|kRendezvousClaim)) p.release.store(generation,std::memory_order_release);
  }
  if(neutral_release) {
   // Publish release, then return to CP. The next admission checks departed before reusing any request cell.
   members.clear();held=false;acquired=false;epoch_cp_writer_hle.store(nullptr,std::memory_order_release);epoch_cp_writer.store(0,std::memory_order_release);epoch_exclusive_guest=false;
#if defined(KYTY_FEX_TEST_HOOKS)
   lock_ranks&=~1u;
#endif
   vm_epoch.unlock();RendezvousPhaseSet(static_cast<RendezvousPhase>(previous_phase));return;
  }
  const auto cleanup_deadline=std::chrono::steady_clock::now()+kDiag;
  const auto deadline=acquired ? std::min(this->deadline,cleanup_deadline) : cleanup_deadline;
  for(const auto& m:members) {
   auto& p=*m.participant;
   if(!generation || (p.request.load(std::memory_order_acquire) & ~kRendezvousClaim)!=generation) continue;
   while(p.departed.load(std::memory_order_acquire)!=generation) {
    if(std::chrono::steady_clock::now()>=deadline) { Trace("STOP RENDEZVOUS_RELEASE_TIMEOUT"); std::_Exit(release_timeout_exit); }
    std::this_thread::yield();
   }
   p.request.store(0,std::memory_order_release);
  }
  if(retained_init) {
   std::lock_guard lock(retained_init_mutex);
   if(retained_init_guest!=this) _exit(77);
   retained_init_guest=nullptr;retained_init_set.store(false,std::memory_order_release);retained_releasing=false;retained_init=false;
  }
  members.clear(); held=false; acquired=false;
  EpochUnlockExclusive(release_phase); RendezvousPhaseSet(static_cast<RendezvousPhase>(previous_phase));
 }
RendezvousExclusive::~RendezvousExclusive() { Release(); errno=saved_errno; }
#if defined(KYTY_FEX_TEST_HOOKS)
// Fixtures use the same rendezvous as the Fiber transaction.
const char* RendezvousForTestImpl(void (*inside)(uint64_t)) {
 RendezvousExclusive rendezvous;
 if(const auto error=rendezvous.Acquire()) return error;
 try { if(inside) inside(rendezvous.generation); }
 catch(...) { Trace("STOP RENDEZVOUS_EFFECT_FAILED resume=0"); _exit(10); }
 return nullptr;
}
uint64_t RendezvousGenerationForTestImpl(uint64_t token,unsigned field) {
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if((lock_ranks & (1u<<1))==0) registry.lock();
 const auto it=children.find(token); if(it==children.end() || !it->second->state->rendezvous_guest) return 0;
 auto& p=*it->second->state->rendezvous_guest;
 switch(field) {
  case 0: return p.request.load(std::memory_order_acquire);
  case 1: return p.ack.load(std::memory_order_acquire);
  case 2: return p.release.load(std::memory_order_acquire);
  case 3: return p.departed.load(std::memory_order_acquire);
  case 4: return p.phase.load(std::memory_order_acquire);
  case 5: return p.deliveries.load(std::memory_order_acquire);
  default: return p.incarnation;
 }
}
#endif
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
unsigned second_fault=0;
bool preflight_only=false;
void (*second_hook)(unsigned)=nullptr;
#endif
uint64_t ThreadError(const std::string& name, unsigned error) { return name.starts_with("Posix::") ? error : static_cast<uint64_t>(static_cast<int64_t>(int32_t(0x80020000u+error))); }
#if defined(KYTY_FEX_GUEST)
// Caller holds child_registry_mutex. Detached children stay registered until finish.
bool GuestSchedThreadLive(uint64_t token) {
 if(token==first_principal_token) return true;
 const auto child=children.find(token);
 if(child==children.end()) return false;
 std::lock_guard lock(child->second->mutex);
 return !child->second->finished;
}
const char* GuestPthreadGetschedparam(SysvCall& call,[[maybe_unused]] uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 static_assert(sizeof(int)==4 && sizeof(Libs::LibKernel::KernelSchedParam)==4);
 auto handles=LockPthreadRegistry();
 std::unique_lock registry(child_registry_mutex);
 const bool live=call.gp[0]!=0 && GuestSchedThreadLive(call.gp[0]);
 int policy=0;
 Libs::LibKernel::KernelSchedParam param {};
 if(const char* error=PthreadGetschedparamLocked(call,live,&policy,&param)) return error;
 handles.unlock();
 if(call.rax!=0) return nullptr;
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 if(!g->child && PthreadGuestStack(&own_stack,&own_size)) { principal_stack_guest=own_stack; principal_stack_size=own_size; }
 registry.unlock();
 // The publication only tries the address space mutex, which a shared reader or the GPU thread may hold under our guard:
 // retry the whole guarded attempt, the registry and the guard dropped between tries. Still busy at the deadline, the refusal stays named.
 static constexpr char publication_busy[]="AGC_SET_FLIP_RETRY_AUTHORITY";
 return M::RetryVmContention(publication_busy,[&]() -> const char* {
  std::lock_guard attempt(child_registry_mutex);
  M::FiberMemoryGuard memory;
  uint64_t policy_host=0,param_host=0;
  if(const char* error=ValidateDirectoryOutput(call.gp[1],rsp,sizeof(policy),1,&policy_host,false)) return error;
  if(const char* error=ValidateDirectoryOutput(call.gp[2],rsp,sizeof(param),1,&param_host,false)) return error;
  if(!M::CpuDestination(call.gp[1],policy_host,sizeof(policy)) || !M::CpuDestination(call.gp[2],param_host,sizeof(param))) return "PTHREAD_GETSCHEDPARAM_OUTPUT_REFUSED";
  const char* error=M::AgcSetFlipPublication([&]() -> const char* {
   // Tracker protection can change under the memory guard. Probe host rights with the publication lock held.
   if(!MemoryInterval(call.gp[1],sizeof(policy),true,&policy_host,false) || !MemoryInterval(call.gp[2],sizeof(param),true,&param_host,false)) return "PTHREAD_GETSCHEDPARAM_OUTPUT_REFUSED";
   std::memcpy(reinterpret_cast<void*>(policy_host),&policy,sizeof(policy));
   std::memcpy(reinterpret_cast<void*>(param_host),&param,sizeof(param));
   return nullptr;
  });
  return error && std::string_view(error)==publication_busy ? publication_busy : error;
 });
#else
 return "PTHREAD_GETSCHEDPARAM_OUTPUT_GUARD_UNAVAILABLE";
#endif
}
const char* GuestPthreadSetschedparam(SysvCall& call) {
 if(call.gp[0]==0 || call.gp[2]==0) { call.rax=Libs::Posix::POSIX_EINVAL; return nullptr; }
 auto handles=LockPthreadRegistry();
 std::lock_guard registry(child_registry_mutex);
 if(!GuestSchedThreadLive(call.gp[0])) { call.rax=Libs::Posix::POSIX_ESRCH; return nullptr; }
 Libs::LibKernel::KernelSchedParam param {};
 {
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
  uint64_t host=0;
  mach_vm_size_t copied=0;
  // Like guarded semaphore copies, avoid a GPU publication wait while holding the registries.
  if(!HlePointerForOutput(call.gp[2],sizeof(param),false,&host,RetainedOutput::Foreign,false) ||
     mach_vm_read_overwrite(mach_task_self(),host,sizeof(param),reinterpret_cast<mach_vm_address_t>(&param),&copied)!=KERN_SUCCESS ||
     copied!=sizeof(param)) return "PTHREAD_SETSCHEDPARAM_INPUT_UNREADABLE";
 }
 call.rax=PthreadSetschedparamLocked(call.gp[0],static_cast<int32_t>(call.gp[1]),param);
 return nullptr;
}
#endif
void FreeChild(Child& child) {
 PthreadRemoveGuestThread(child.token);
 // Automatic stacks are guest Stack ranges (FreeGuestMemory accepts Runtime/Code only).
 if(child.owns_stack) { if(thread_mutant!=6 && !(child.flexible_stack ? Libs::LibKernel::Memory::KernelMunmap(child.mapping,child.mapping_size)==0 : g->options.free_guest(child.mapping,child.mapping_size))) { Trace("EXIT76 site=child_stack_release"); _exit(76); } --live_stacks; }
 if(child.attr!=nullptr) Libs::LibKernel::PthreadAttrDestroy(&child.attr);
 --live_children;
}
void* GuestChildMain(void* argument) {
 // A detached child can leave both registries before this native entry returns.
 const auto lifetime=static_cast<Child*>(argument)->shared_from_this();
 auto& child=*lifetime;
 g=child.state.get();
 PthreadSelectGuestThread(child.token);
 g->guest_thread=pthread_self();
 bool initialized=thread_mutant==4 ? false : InitializeThreadContext();
#if defined(KYTY_FEX_GUEST)
 if(child.second_guest && child.fault_guest==4) initialized=false;
 Libs::LibKernel::Memory::RuntimeAllocation(child.second_guest);
#endif
 const bool context_counted=g->ctx!=nullptr;
 if(context_counted) ++live_contexts;
 uint64_t own_tls=0;
 if(initialized) {
  Libs::LibKernel::PthreadInitSelfForFex(child.attr);
  uint64_t fs=g->options.thread_tls!=nullptr ? g->options.thread_tls() : 0;
#if defined(KYTY_FEX_GUEST)
  const bool tls_fault=child.second_guest && child.fault_guest==3;
#else
  const bool tls_fault=false;
#endif
  if(fs==0) {
   own_tls=g->options.alloc_guest(0x4000);
   if(own_tls!=0) { *Common::GuestMemory::Pointer<uint64_t>(own_tls,8)=own_tls; fs=own_tls; }
#if defined(KYTY_FEX_GUEST)
   if(own_tls!=0) RetainThreadTls(own_tls,0x4000,true);
#endif
  }
  if(fs==0) initialized=false;
  else { if(thread_mutant==3) *Common::GuestMemory::Pointer<uint64_t>(fs,8)=0; SetFsBase(fs); g->thread->CurrentFrame->State.gs_cached=fs; ++live_tls; if(thread_mutant==9 || tls_fault) initialized=false; }
 }
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::RuntimeAllocation(false);
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 // Injected lateness of the candidate before it reports ready (the creation measures it, never decides on it).
 if(child.second_guest) if(const auto delay=ready_delay_ms.exchange(0)) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
#endif
 {
  std::unique_lock lock(child.mutex);
#if defined(KYTY_FEX_GUEST)
  stack_t signal_stack {}; sigset_t ready_mask; sigaltstack(nullptr,&signal_stack); pthread_sigmask(SIG_SETMASK,nullptr,&ready_mask);
  bool signal_ok=signal_stack.ss_sp!=nullptr && ARMEmitter::Buffer::ScopedCodeWrite::CurrentDepth()==0;
  for(int signal=1;signal<NSIG;++signal) if(sigismember(&ready_mask,signal)!=sigismember(&child.caller_mask,signal)) signal_ok=false;
  if(child.second_guest && (!signal_ok || sigismember(&ready_mask,SIGBUS) || sigismember(&ready_mask,SIGSEGV))) initialized=false;
  child.context_identity=reinterpret_cast<uint64_t>(g->ctx.get());
  child.fs_guest=g->thread ? g->thread->CurrentFrame->State.fs_cached : 0; child.gs_guest=g->thread ? g->thread->CurrentFrame->State.gs_cached : 0;
  child.initialized=initialized;
  if(!child.second_guest || child.fault_guest!=5) child.ready=true;
#else
  child.initialized=initialized; child.ready=true;
#endif
  child.cv.notify_all();
  child.cv.wait(lock,[&] { return child.start; });
 }
 if(initialized && !child.abandon) {
  stack_t alternate {}; sigset_t mask; sigaltstack(nullptr,&alternate); pthread_sigmask(SIG_SETMASK,nullptr,&mask);
  bool mask_matches=true;
  for(int signal=1;signal<NSIG;++signal) if(sigismember(&mask,signal)!=sigismember(&child.caller_mask,signal)) mask_matches=false;
  if(!mask_matches || ARMEmitter::Buffer::ScopedCodeWrite::CurrentDepth()!=0) _exit(74);
  g->initialized=true;
#if defined(KYTY_FEX_GUEST)
#endif
  const auto result=Call(child.entry,{child.arg},child.stack+child.stack_size,"guest child entry");
  child.result=result.rax;
  if(!result.returned && !result.thread_exit) { Trace("THREAD_FAILED token=%llx reason=%s",(unsigned long long)child.token,result.reason.c_str()); Finish(result); }
  if(g->thread_dtors!=0) { g->exit_requested=false; const auto dtors=Call(g->thread_dtors,{},child.stack+child.stack_size,"thread dtors"); if(dtors.thread_exit) child.result=dtors.rax; else if(!dtors.returned) Finish(dtors); }
#if defined(KYTY_FEX_GUEST)
  // POSIX key destructors, at most PTHREAD_DESTRUCTOR_ITERATIONS (4) passes; each value is cleared before its call.
  for(int pass=0;pass<4;++pass) {
   bool called=false; uint64_t destructor=0,value=0; size_t limit=SIZE_MAX;
   for(size_t index=0;PthreadTlsNextDestructor(index,limit,destructor,value);++index) {
    called=true;
    if(!PthreadGuestCallback(destructor,false)) { RunResult stopped; stopped.reason="TLS_DESTRUCTOR_CODE_IDENTITY_REJECTED"; Finish(stopped); }
    g->exit_requested=false; const auto ran=Call(destructor,{value},child.stack+child.stack_size,"tls key destructor"); if(!ran.returned && !ran.thread_exit) Finish(ran);
   }
   if(!called) break;
  }
#endif
  PrintSummary("child returned");
  g->initialized=false;
 }
#if defined(KYTY_FEX_GUEST)
 // Exit section. A published child retires logically under E shared, then the registry and the memory guard:
 // exiting first, then its TLS, errno and localtime are released, then child-private leaves the inventory and the logical counters
 // move; its stack (child-stack) and its place stay until join. The FEX destruction follows with E released. A candidate that
 // was never published (abandoned or failed) is internal to its creation, which holds E exclusively and waits for it:
 // it never takes E and never contributed to the usable contexts.
 // No future guest entry. Publish before the exit section can wait on E; late signals cannot touch FEX.
 if(rendezvous_current) { rendezvous_current->available.store(0,std::memory_order_release); rendezvous_current->phase.store(uint64_t(RendezvousPhase::Finished),std::memory_order_release); }
 EpochPoint(10,child.token,child.creation_generation);
 const bool published=child.usable_guest;
 {
  std::optional<EpochSection> section;
  if(published) section.emplace("exit",child.token,child.creation_generation);
  { std::lock_guard lock(child_registry_mutex); child.quiescent_guest=false; child.exiting_guest=true; }
#if defined(KYTY_FEX_TEST_HOOKS)
  if(child_point_hook) child_point_hook(5);
#endif
#if defined(KYTY_FEX_GUEST)
  { std::lock_guard registry(child_registry_mutex); Libs::LibKernel::Memory::FiberMemoryGuard memory; FiberOwnerExit(child.token); }
#endif
  // Release any suspended blocking-wait state before tearing down TLS and host pthread self.
  ClearSuspendedGuestWaitState();
  // TLS release and the pthread self take the handle registry and the child registry themselves: never under ours.
  if(g->options.free_thread_tls!=nullptr) g->options.free_thread_tls();
  if(own_tls!=0 && !ReleaseThreadTls(own_tls,0x4000,g->options.free_guest)) { Trace("EXIT76 site=own_tls_free"); _exit(76); }
  if(g->thread!=nullptr && g->thread->CurrentFrame->State.fs_cached!=0) --live_tls;
  if(Libs::LibKernel::PthreadSelfOrNull()!=nullptr) Libs::LibKernel::PthreadDestroySelfForFex();
  {
   std::lock_guard lock(child_registry_mutex); Libs::LibKernel::Memory::FiberMemoryGuard memory;
   DestroyThreadGuestMemory(); g->tls_ranges.clear(); g->wait_handles={}; g->suspended_wait_handles={};
   if(published) { child.retired_guest=true; child.usable_guest=false; --usable_contexts; ++retiring_contexts; }
   Trace("EXIT_SECTION token=%llx gen=%llu retired=%d released=child-private usable=%llu",(unsigned long long)child.token,(unsigned long long)child.creation_generation,published,(unsigned long long)usable_contexts.load());
  }
 }
 EpochPoint(4,child.token,child.creation_generation);
#if defined(KYTY_FEX_TEST_HOOKS)
 { std::unique_lock lock(retired_hold_mutex);
   if(published && retired_hold_token==child.token) { retired_held=true; retired_hold_cv.notify_all(); EpochPoint(5,child.token,0); retired_hold_cv.wait_for(lock,std::chrono::seconds(5),[] { return retired_hold_token==0; }); retired_held=false; } }
#endif
 DestroyThreadFex();
 EpochPoint(13,child.token,child.creation_generation);
 if(context_counted) --live_contexts;
 if(published) --retiring_contexts;
#else
#if defined(KYTY_FEX_GUEST)
 { std::unique_lock lock(child_registry_mutex);
#if defined(KYTY_FEX_GUEST)
  if(!child.second_guest && !pending_cv.wait_for(lock,kDiag,[] { return !pending_child; })) { Trace("PENDING_EXIT_TIMEOUT"); _exit(10); }
#endif
  child.quiescent_guest=false; child.exiting_guest=true; }
#if defined(KYTY_FEX_TEST_HOOKS)
 if(child_point_hook) child_point_hook(5);
#endif
#endif
 if(g->options.free_thread_tls!=nullptr) g->options.free_thread_tls();
 if(own_tls!=0 && !g->options.free_guest(own_tls,0x4000)) { Trace("EXIT76 site=own_tls_free_exit"); _exit(76); }
 if(g->thread!=nullptr && g->thread->CurrentFrame->State.fs_cached!=0) --live_tls;
 if(Libs::LibKernel::PthreadSelfOrNull()!=nullptr) Libs::LibKernel::PthreadDestroySelfForFex();
 DestroyThreadContext();
 if(context_counted) --live_contexts;
#endif
 Trace("THREAD_EXIT token=%llx result=%llx",(unsigned long long)child.token,(unsigned long long)child.result);
 ++exited_children;
#if defined(KYTY_FEX_GUEST)
 if(published) {
  EpochSection section("detach_exit",child.token,child.creation_generation);
  bool detached=false;
  {
   std::lock_guard registry(child_registry_mutex);
   { std::lock_guard lock(child.mutex); child.finished=true; child.cv.notify_all(); }
   detached=child.detached_guest;
   if(detached) children.erase(child.token);
  }
  if(detached) { FreeChild(child); }
 } else
#endif
 { std::lock_guard lock(child.mutex); child.finished=true; child.cv.notify_all(); }
 g=nullptr;
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
struct SuspendedJoin {
 bool active=false;
 uint64_t rip=0;
 uint64_t rsp=0;
 uint64_t token=0;
 std::shared_ptr<Child> child;
 std::chrono::steady_clock::time_point deadline{};
};
thread_local SuspendedJoin g_suspended_join{};
void AbandonSuspendedJoin() {
 if(!g_suspended_join.active) return;
 auto saved=std::move(g_suspended_join);
 g_suspended_join={};
 if(saved.child) {
  std::lock_guard lock(child_registry_mutex);
  saved.child->claimed=false;
 }
}
#endif
bool GuestThreadCall(const std::string& name, SysvCall& call, const char** error) {
 const bool create=name=="LibKernel::PthreadCreate" || name=="Posix::pthread_create";
 const bool join=name=="LibKernel::PthreadJoin" || name=="Posix::pthread_join";
 const bool exit=name=="LibKernel::PthreadExit" || name=="Posix::pthread_exit";
#if defined(KYTY_FEX_GUEST)
 const bool detach=name=="Posix::pthread_detach";
#else
 const bool detach=false;
#endif
 if(!create && !join && !exit && !detach) return false;
 const auto fail=[&](const char* reason) { *error=reason; return true; };
#if defined(KYTY_FEX_GUEST)
 if(exit && g->delivering_exception) return fail("KERNEL_RAISE_EXCEPTION_HANDLER_EXIT");
#endif
#if defined(KYTY_FEX_GUEST)
 if(exit) { std::lock_guard lock(child_registry_mutex); if(pending_child) return fail("PENDING_EXIT_REFUSED"); }
#endif
 if(exit) { if(!g->child) return fail("principal exit not admitted"); g->exit_requested=true; g->exit_result=call.gp[0]; call.rax=g->exit_result; return true; }
#if defined(KYTY_FEX_GUEST)
 if(detach) {
  const auto token=call.gp[0];
  if(token==0) { call.rax=ThreadError(name,22); return true; }
  std::shared_ptr<Child> child;
  bool finished=false;
  {
   std::lock_guard registry(child_registry_mutex);
   if(pending_child) return fail("PENDING_DETACH_REFUSED");
   const auto found=children.find(token);
   if(found==children.end()) { call.rax=ThreadError(name,3); return true; }
   child=found->second;
   if(child->claimed || child->detached_guest) { call.rax=ThreadError(name,22); return true; }
   const int result=pthread_detach(child->native);
   if(result!=0) {
    if(result!=EINVAL && result!=ESRCH) return fail("PTHREAD_DETACH_NATIVE_ERROR");
    call.rax=ThreadError(name,result==EINVAL ? 22 : 3); return true;
   }
   child->detached_guest=true;
   { std::lock_guard lock(child->mutex); finished=child->finished; }
   if(finished) children.erase(token);
  }
  // No wait or epoch release. The child owns its State through the native return, including finished-before-detach.
  if(finished) { FreeChild(*child); }
  call.rax=0;
  return true;
 }
#endif
 uint64_t cell=0;
 if(join) {
  if(call.gp[1]!=0 && (call.gp[1]%8!=0 || !HlePointer(call.gp[1],8,true,&cell))) return fail("join result cell rejected");
#if defined(KYTY_FEX_GUEST)
  { std::lock_guard lock(child_registry_mutex); if(pending_child) return fail("PENDING_JOIN_REFUSED"); }
#endif
  const auto token=call.gp[0];
  if(token==PthreadCurrentToken()) { call.rax=ThreadError(name,35); return true; }
  std::shared_ptr<Child> child;
#if defined(KYTY_FEX_GUEST)
  // OpJoinOutput at admission (before the claim): the result cell is disjoint from every inventoried resource but the caller's own
  // stack. Then E is released for the native join and taken back, with no lock held, for the effect section.
  if(call.gp[1]!=0) {
   std::lock_guard registry(child_registry_mutex); Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const InventoryEntry* hit=nullptr;
   if(const char* error=InventoryOutput(OpJoinOutput,call.gp[1],8,{},&hit)) { if(hit) InventoryRefusal(OpJoinOutput,call.gp[1],8,*hit); return fail(error); }
  }
#endif
#if defined(KYTY_FEX_GUEST)
  uint64_t cur_rip=0,cur_rsp=0;
  const bool has_identity=GuestWaitCurrentIdentity(&cur_rip,&cur_rsp);
  SuspendedJoin resumed_join{};
  if(has_identity && g_suspended_join.active &&
     g_suspended_join.rip==cur_rip && g_suspended_join.rsp==cur_rsp &&
     g_suspended_join.token==token && g_suspended_join.child) {
   resumed_join=std::move(g_suspended_join);
   g_suspended_join={};
   child=resumed_join.child;
  } else {
   if(has_identity && g_suspended_join.active) AbandonSuspendedJoin();
   std::lock_guard lock(child_registry_mutex);
   const auto found=children.find(token);
   if(found==children.end() || found->second->claimed) { call.rax=ThreadError(name,3); return true; }
   child=found->second;
   if(child->detached_guest) { call.rax=ThreadError(name,22); return true; }
   child->claimed=true;
  }
  EpochBlockGuest epoch;
  auto join_deadline=resumed_join.active ? resumed_join.deadline : (std::chrono::steady_clock::now()+kDiag);
  epoch.Release();
  {
   std::unique_lock lock(child->mutex);
   bool reported=false;
   while(!child->finished) {
    const auto now=std::chrono::steady_clock::now();
    if(now>=join_deadline) {
     if(!reported) {
      lock.unlock();
      StallGuest("JOIN_STALL","join",token,child->creation_generation,"child_finished");
      reported=true;
      lock.lock();
     } else {
      child->cv.wait_for(lock,std::chrono::milliseconds(10),[&] { return child->finished; });
     }
    } else {
     const auto slice=std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10),join_deadline-now);
     child->cv.wait_for(lock,slice,[&] { return child->finished; });
    }
    if(!child->finished && has_identity && GuestExceptionWaitInterruptPending()) {
     // Preserve child->claimed across the signal handler so concurrent detach/join cannot steal ownership.
     lock.unlock();
     epoch.Reacquire();
     g_suspended_join={true,cur_rip,cur_rsp,token,child,join_deadline};
     MarkGuestWaitInterruptedForSignal();
     return true;
    }
   }
  }
#else
  { std::lock_guard lock(child_registry_mutex); const auto found=children.find(token); if(found==children.end() || found->second->claimed) { call.rax=ThreadError(name,3); return true; } child=found->second; child->claimed=true; }
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
  // BEFORE_REMOVE: E released, child finished and still registered, no product lock or child mutex held.
  if(join_hook) join_hook(1,token);
#endif
  const int result=pthread_join(child->native,nullptr);
#if defined(KYTY_FEX_GUEST)
  epoch.Reacquire();
#endif
  if(result!=0) { std::lock_guard lock(child_registry_mutex); child->claimed=false; call.rax=ThreadError(name,result); return true; }
  const auto value=child->result;
  { std::lock_guard lock(child_registry_mutex); children.erase(token); }
  FreeChild(*child); ++joined_children;
#if defined(KYTY_FEX_TEST_HOOKS)
  // AFTER_REMOVE: E held shared again, token removed from both registries, no product lock held.
  if(join_hook) join_hook(2,token);
#endif
#if defined(KYTY_FEX_GUEST)
  if(cell!=0) {
   std::lock_guard registry(child_registry_mutex); Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const InventoryEntry* hit=nullptr;
   // After the join the effect is consumed: a conflict here is never an admission refusal (not mutated=0).
   if(InventoryOutput(OpJoinOutput,call.gp[1],8,{},&hit)) return fail("JOIN_OUTPUT_CHANGED");
   if(!HlePointer(call.gp[1],8,true,&cell)) return fail("join output protection changed");
   std::memcpy(reinterpret_cast<void*>(cell),&value,8);
  }
#else
  if(cell!=0) { if(!HlePointer(call.gp[1],8,true,&cell)) return fail("join output protection changed"); std::memcpy(reinterpret_cast<void*>(cell),&value,8); }
#endif
  call.rax=0;
#if defined(KYTY_FEX_GUEST)
  // Witness of the place freed by FreeChild above (counters read under E, right after it).
#endif
  return true;
 }
#if defined(KYTY_FEX_GUEST)
 if(Libs::Fiber::HasActiveContext()) return fail("ACTIVE_FIBER_REFUSED");
#endif
#if defined(KYTY_FEX_GUEST)
 // First creation: the same exclusive epoch as every later one, from its checks (L0) to its start gate (L3).
 prechild_history.store(true,std::memory_order_release);
 EpochExclusive epoch(creation_generation+1);
 { uint64_t stack=0,size=0; if(!g->child && PthreadGuestStack(&stack,&size)) { std::lock_guard lock(child_registry_mutex); principal_stack_guest=stack; principal_stack_size=size; } }
#endif
#if defined(KYTY_FEX_GUEST)
 if(live_children.load()!=0) return fail("SECOND_CREATE_REFUSED");
#endif
 if(g->options.free_guest==nullptr) return fail("create requires owned guest memory teardown");
 if(call.gp[0]%8!=0 || !HlePointer(call.gp[0],8,true,&cell)) return fail("create output cell rejected");
 if(call.gp[0]==call.gp[1]) return fail("create output aliases attribute handle");
 uint64_t previous=0; std::memcpy(&previous,reinterpret_cast<void*>(cell),8);
 { std::lock_guard lock(child_registry_mutex); if(children.contains(previous)) return fail("create output already owns a live child"); }
 uint64_t host_entry=0;
 const auto range=FindRange(call.gp[2]);
 if(range==nullptr || !range->live || !HlePointer(call.gp[2],1,false,&host_entry)) return fail("create entry outside guest executable code");
 if(!g->options.tso && !g->options.allow_no_tso && !(thread_mutant==5 && range->module=="thread-model-litmus-worker")) return fail("create requires software TSO; unsafe control restricted to synthetic litmus");
 if(name=="LibKernel::PthreadCreate" && call.gp[4]!=0) { uint64_t host=0; bool ended=false; for(unsigned n=1;n<=256;++n) { if(!HlePointer(call.gp[4],n,false,&host)) return fail("thread name interval rejected"); if(reinterpret_cast<const char*>(host)[n-1]==0) { ended=true; break; } } if(!ended) return fail("thread name unterminated"); }
 auto child=std::make_shared<Child>();
 if(!PthreadSnapshotGuestAttr(call.gp[1],&child->attr,HlePointer)) return fail("create attribute identity rejected");
 int detached=0;
 Libs::LibKernel::PthreadAttrGetdetachstate(&child->attr,&detached);
 if(detached!=0) { Libs::LibKernel::PthreadAttrDestroy(&child->attr); return fail("detached creation explicitly refused"); }
 void* address=nullptr;
 Libs::LibKernel::PthreadAttrGetstack(&child->attr,&address,&child->stack_size);
 child->stack=reinterpret_cast<uint64_t>(address);
 if(child->stack_size<0x4000 || child->stack_size>64*1024*1024) { Libs::LibKernel::PthreadAttrDestroy(&child->attr); return fail("guest stack extent refused"); }
 child->owns_stack=address==nullptr;
 if(child->owns_stack) {
  size_t guard=0; Libs::LibKernel::PthreadAttrGetguardsize(&child->attr,&guard);
  if(guard>0x100000) { Libs::LibKernel::PthreadAttrDestroy(&child->attr); return fail("guest stack guard extent refused"); }
  // Without a guard two adjacent Stack ranges would merge and report both stacks as one.
  if(guard==0) { Libs::LibKernel::PthreadAttrDestroy(&child->attr); return fail("guest stack without guard refused"); }
  guard=(guard+0x3fff)&~size_t(0x3fff);
  // x86 adds 1 MiB to every automatic stack, then rounds it; the attribute keeps the requested guard.
  child->stack_size=(child->stack_size+0x100000+0x3fff)&~size_t(0x3fff);
  child->mapping_size=child->stack_size+guard;
#if defined(KYTY_FEX_GUEST)
  child->mapping=Libs::LibKernel::Memory::AllocateGuestStackMemory(0,child->mapping_size,Common::VirtualMemory::Mode::ReadWrite,"stack");
  child->flexible_stack=child->mapping!=0;
#else
  child->mapping=g->options.alloc_guest(child->mapping_size);
#endif
  if(child->mapping!=0) {
   child->stack=child->mapping+guard;
#if defined(KYTY_FEX_GUEST)
   if(guard!=0 && Libs::LibKernel::Memory::KernelMprotect(reinterpret_cast<void*>(child->mapping),guard,0)!=0) { if(Libs::LibKernel::Memory::KernelMunmap(child->mapping,child->mapping_size)!=0) { Trace("EXIT76 site=guard_stack_unmap"); _exit(76); } child->mapping=0; child->stack=0; }
#else
   if(guard!=0 && [&] { const Common::VirtualMemory::HostChange change; return mprotect(Common::GuestMemory::Pointer<void>(child->mapping,guard),guard,PROT_NONE); }()!=0) { g->options.free_guest(child->mapping,child->mapping_size); child->mapping=0; child->stack=0; }
#endif
  }
 } else Libs::LibKernel::PthreadAttrSetguardsize(&child->attr,0); // A supplied stack has no guard.
 uint64_t host_stack=0;
 if(child->stack==0 || !HlePointer(child->stack,child->stack_size,true,&host_stack)) { if(child->owns_stack && child->stack!=0 && !(child->flexible_stack ? Libs::LibKernel::Memory::KernelMunmap(child->mapping,child->mapping_size)==0 : g->options.free_guest(child->mapping,child->mapping_size))) { Trace("EXIT76 site=stack_check_unmap"); _exit(76); } Libs::LibKernel::PthreadAttrDestroy(&child->attr); return fail("guest stack interval rejected"); }
 if(child->owns_stack) ++live_stacks;
 Libs::LibKernel::PthreadAttrSetstack(&child->attr,reinterpret_cast<void*>(child->stack),child->stack_size);
 child->token=PthreadRegisterGuestThread(child->attr);
 child->entry=call.gp[2]; child->arg=call.gp[3];
 child->state=std::make_unique<State>();
 auto& state=*child->state;
 state.options=g->options; state.thread_dtors=g->thread_dtors; state.child=true; state.thunk_page=g->thunk_page; state.done=g->done; state.error_trap=g->error_trap;
 state.imports=g->imports; state.import_index=g->import_index; state.ranges=g->ranges; state.policy=g->policy; state.result_policy=g->result_policy;
 for(auto& import:state.imports) import.calls=0;
 for(auto& range:state.ranges) { range.translations=0; range.first_block=0; }
 ++live_children;
 pthread_sigmask(SIG_SETMASK,nullptr,&child->caller_mask);
 int result=thread_mutant==1 ? EAGAIN : CreateJitThread(&child->native,GuestChildMain,child.get());
 if(result!=0) { FreeChild(*child); call.rax=ThreadError(name,11); return true; }
 ++created_children;
#if defined(KYTY_FEX_GUEST)
 { std::unique_lock lock(child->mutex); bool reported=false;
   while(!child->cv.wait_for(lock,kDiag,[&] { return child->ready; })) if(!reported) { lock.unlock(); StallGuest("READY_STALL","P2",child->token,creation_generation+1,"candidate_ready"); reported=true; lock.lock(); } }
#else
 { std::unique_lock lock(child->mutex); child->cv.wait(lock,[&] { return child->ready; }); }
#endif
 if(!child->initialized || !HlePointer(call.gp[0],8,true,&cell)) {
  { std::lock_guard lock(child->mutex); child->abandon=true; child->start=true; child->cv.notify_all(); }
  pthread_join(child->native,nullptr); FreeChild(*child); ++joined_children;
  call.rax=ThreadError(name,12); return true;
 }
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(child_point_hook) child_point_hook(4);
#endif
#if defined(KYTY_FEX_GUEST)
 { std::lock_guard lock(child_registry_mutex); child->creation_generation=++creation_generation; child->usable_guest=true; ++usable_contexts; children.emplace(child->token,child); }
 // This creation consumes a generation without a commit witness: its own witness is the oracle's origin.
#else
 { std::lock_guard lock(child_registry_mutex); children.emplace(child->token,child); }
#endif
 std::memcpy(reinterpret_cast<void*>(cell),&child->token,8);
 { std::lock_guard lock(child->mutex); child->start=true; child->cv.notify_all(); }
 if(thread_mutant==2) { std::unique_lock lock(child->mutex); child->cv.wait(lock,[&] { return child->finished; }); }
 call.rax=0;
 return true;
}
}
#include "fex/guestStop.inc.h"
ThreadResources GuestThreadResources() { return {live_children.load(),live_contexts.load(),live_stacks.load(),live_tls.load(),live_altstacks.load(),created_children.load(),exited_children.load(),joined_children.load(),live_callrets.load()}; }
void ThreadMutationForTest(unsigned mode) { thread_mutant=mode; }
bool HardwareTsoThreadForTest() { return hardware_tso_thread; }
#if defined(KYTY_FEX_GUEST)
namespace {
#if defined(KYTY_FEX_TEST_HOOKS)
// The cause of the historical single-child refusal of a guard mprotect, emitted at the deciding branch under the
// registry, bound to the open call; only inside the mprotect admission (MprotectCall) when enabled.
void AdmissionCause(const char* branch,uint64_t count) {
}
#endif
const char* AdmitFiberChild(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,const char** branch) {
 const auto refuse=[&](const char* why,const char* error="CHILD_STATE_REFUSED") { if(branch) *branch=why; return error; };
 const auto count=live_children.load();
 if(count==0) return children.empty() ? nullptr : refuse("zero_count_registry_nonempty");
#if defined(KYTY_FEX_TEST_HOOKS)
 if(count!=1) { AdmissionCause("child_count",count); return refuse("child_count"); }
 if(children.size()!=1) { AdmissionCause("registry_size",children.size()); return refuse("registry_size"); }
#else
 if(count!=1) return refuse("child_count");
 if(children.size()!=1) return refuse("registry_size");
#endif
 const auto child=children.begin()->second;
 if(!child->initialized) return refuse("child_uninitialized");
 if(child->exiting_guest) return refuse("child_exiting");
 if(child->claimed) return refuse("child_claimed");
 if(!child->state) return refuse("child_state_absent");
 if(!child->quiescent_guest) return refuse("child_not_quiescent","CHILD_NOT_QUIESCENT");
 auto& state=*child->state;
 const auto fs=child->fs_guest,gs=child->gs_guest;
 const auto known=[&](uint64_t address) { for(const auto& r:state.tls_ranges) if(r.size!=0 && address>=r.address && address-r.address<r.size) return true; return false; };
 if(state.tls_ranges.empty()) return refuse("child_tls_empty");
 if(!known(fs)) return refuse("child_fs_unknown");
 if(!known(gs)) return refuse("child_gs_unknown");
 if(std::any_of(state.wait_handles.begin(),state.wait_handles.end(),[](uint64_t a) { return a==0; })) return refuse("child_wait_handle_absent");
 ranges->push_back({child->stack,child->stack_size,"stack"});
 if(child->owns_stack) ranges->push_back({child->mapping,child->mapping_size,"stack"});
 ranges->insert(ranges->end(),state.tls_ranges.begin(),state.tls_ranges.end());
#if defined(KYTY_FEX_GUEST)
 if(state.errno_mapping!=0) ranges->push_back({state.errno_mapping,0x4000,"tls"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(state.localtime_mapping!=0) ranges->push_back({state.localtime_mapping,0x4000,"tls"});
#endif
 for(unsigned i=0;i<4;++i) ranges->push_back({state.wait_handles[i],i<2 ? 8u : 256u,"wait_handle"});
 for(unsigned i=0;i<4;++i) if(state.suspended_wait_handles[i]!=0) ranges->push_back({state.suspended_wait_handles[i],i<2 ? 8u : 256u,"suspended_wait_handle"});
 *token=child->token;
 return nullptr;
}

#if defined(KYTY_FEX_GUEST)
// Resources of every live child except the State `except`. Caller holds child_registry_mutex (stack, mapping, TLS) and
// the memory guard: under process-registry the lazy errno/localtime pages are allocated and published under that guard
// (guestOpen/guestLocaltime), so a page is either listed here or allocated after the caller's transaction.
void SemaChildRanges(const State* except,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges) {
#if defined(KYTY_FEX_GUEST)
 // Historical classes only: the first two members by token, never a retired one; the others are multi-child entries.
 std::vector<uint64_t> first_guest; for(const auto& [id,child]:children) first_guest.push_back(id);
 std::sort(first_guest.begin(),first_guest.end()); if(first_guest.size()>2) first_guest.resize(2);
#endif
 for(const auto& [id,child]:children) {
#if defined(KYTY_FEX_GUEST)
  if(child->retired_guest || std::find(first_guest.begin(),first_guest.end(),id)==first_guest.end()) continue;
#endif
  if(!child->state || child->state.get()==except) continue;
  const auto& state=*child->state;
  ranges->push_back({child->stack,child->stack_size,"stack"});
  if(child->owns_stack) ranges->push_back({child->mapping,child->mapping_size,"stack"});
  ranges->insert(ranges->end(),state.tls_ranges.begin(),state.tls_ranges.end());
#if defined(KYTY_FEX_GUEST)
  if(state.errno_mapping!=0) ranges->push_back({state.errno_mapping,0x4000,"tls"});
#endif
#if defined(KYTY_FEX_GUEST)
  if(state.localtime_mapping!=0) ranges->push_back({state.localtime_mapping,0x4000,"tls"});
#endif
 }
}
// Child caller only, same locks: its pthread stack range must equal its own registry record (token and State). Then its
// "stack" entries (usable stack and guard mapping, never its TLS or errno) leave the exclusions. False: nothing removed.
bool SemaOwnStack(uint64_t stack,uint64_t stack_size,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges) {
 const auto self=children.find(PthreadCurrentToken());
 if(self==children.end() || !g->child || self->second->state.get()!=g || self->second->stack!=stack || self->second->stack_size!=stack_size) return false;
 const auto& c=*self->second;
 std::erase_if(*ranges,[&](const auto& r) { return std::string_view(r.resource)=="stack" && ((r.address==c.stack && r.size==c.stack_size) || (c.owns_stack && r.address==c.mapping && r.size==c.mapping_size)); });
 return true;
}
// Resources of the principal for a child caller, same locks: its stack (recorded by the principal), its TLS ranges
// (kept under child_registry_mutex) and its errno/localtime pages (published under the memory guard). The principal
// State lives for the whole process. Returns false when the inventory is not proven.
bool SemaPrincipalRanges(uint64_t stack,uint64_t stack_size,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges) {
 if(principal_guest==nullptr || principal_guest==g || stack==0 || stack_size==0) return false;
 const auto& state=*principal_guest;
 ranges->push_back({stack,stack_size,"main_stack"});
 ranges->insert(ranges->end(),state.tls_ranges.begin(),state.tls_ranges.end());
#if defined(KYTY_FEX_GUEST)
 if(state.errno_mapping!=0) ranges->push_back({state.errno_mapping,0x4000,"main_errno"});
 if(state.boot_env_mapping!=0) ranges->push_back({state.boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(state.localtime_mapping!=0) ranges->push_back({state.localtime_mapping,0x4000,"main_localtime"});
#endif
 return true;
}
// process-registry Create admission, caller holds child_registry_mutex and the memory guard: every live child (at most two, running
// or parked) is published, initialized and not leaving; its resources are excluded from the Create arguments. Unlike
// zero-child, no child has to be quiescent: Create only reads the name and writes eight bytes outside every other context's
// resources (principal data, or a live local of a child caller in its own stack while it is blocked in this call).
const char* AdmitSemaChildren(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,size_t* live) {
#if defined(KYTY_FEX_GUEST)
 // Under E no creation is pending here (assertion); up to K places, retired members only bring their stack.
 if(pending_child) { Trace("ASSERT pending_create_sema"); _exit(10); }
 const auto count=live_children.load();
 if(count!=children.size() || count>kChildPlaces) return "CHILD_STATE_REFUSED";
 for(const auto& [id,child]:children) {
  if(child->retired_guest || child->exiting_guest) { *token=id; continue; } // inside or after its exit section: resources only
  if(!child->initialized || child->claimed || child->exiting_guest || !child->state) return "CHILD_STATE_REFUSED";
  *token=id;
 }
#else
#if defined(KYTY_FEX_GUEST)
 if(pending_child) return "CHILD_PENDING_REFUSED";
#endif
 const auto count=live_children.load();
 if(count!=children.size() || count>2) return "CHILD_STATE_REFUSED";
 for(const auto& [id,child]:children) {
  if(!child->initialized || child->claimed || child->exiting_guest || !child->state) return "CHILD_STATE_REFUSED";
  *token=id;
 }
#endif
 SemaChildRanges(nullptr,ranges);
 *live=count;
 return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
unsigned mprotect_mutant=0;
#endif
const char* AdmitMprotectChild(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token) {
#if defined(KYTY_FEX_TEST_HOOKS)
 if(mprotect_mutant!=0 && live_children.load()==1 && children.size()==1) {
  auto& child=*children.begin()->second;
  const auto claimed=child.claimed,exiting=child.exiting_guest,quiescent=child.quiescent_guest;
  const auto fs=child.fs_guest,wait=child.state->wait_handles[0];
  if(mprotect_mutant==1) child.claimed=true;
  if(mprotect_mutant==2) child.exiting_guest=true;
  if(mprotect_mutant==3) live_children.store(2);
  if(mprotect_mutant==4) child.fs_guest=0;
  if(mprotect_mutant==5) child.state->wait_handles[0]=0;
  if(mprotect_mutant==6) child.quiescent_guest=false;
  const char* error=AdmitFiberChild(ranges,token);
  child.claimed=claimed; child.exiting_guest=exiting; child.quiescent_guest=quiescent; child.fs_guest=fs; child.state->wait_handles[0]=wait; live_children.store(1);
  return error;
 }
#endif
 return AdmitFiberChild(ranges,token);
}
#if defined(KYTY_FEX_GUEST)
State* MprotectChildState(uint64_t token) {
 const auto found=children.find(token);
 if(token==0 || found==children.end() || children.size()!=1 || !found->second->initialized || found->second->claimed || found->second->exiting_guest || !found->second->quiescent_guest) return nullptr;
 return found->second->state.get();
}
#endif
const char* CheckMprotectState(uint64_t token) {
 if(token!=0) {
  if(children.size()!=1 || live_children.load()!=1 || !children.contains(token) || !children.at(token)->state) return "JIT_STATE_UNPROVEN";
  const auto& state=*children.at(token)->state;
  if(state.thunk_page!=g->thunk_page || state.done!=g->done || state.error_trap!=g->error_trap || state.ranges.size()!=g->ranges.size() || state.imports.size()!=g->imports.size()) return "JIT_STATE_UNPROVEN";
  for(size_t i=0;i<g->ranges.size();++i) {
   const auto& a=g->ranges[i]; const auto& b=state.ranges[i];
   if(a.base!=b.base || a.size!=b.size || a.live!=b.live || a.module!=b.module || (!a.live && (a.translations!=0 || b.translations!=0))) return "JIT_STATE_UNPROVEN";
  }
  for(size_t i=0;i<g->imports.size();++i) {
   const auto& a=g->imports[i]; const auto& b=state.imports[i];
   if(a.kind!=b.kind || a.signature!=b.signature || a.host_function!=b.host_function || a.adapter!=b.adapter || a.name!=b.name || a.dbg_name!=b.dbg_name) return "JIT_STATE_UNPROVEN";
  }
 }
 return nullptr;
}
#endif
#include "fex/guestInventory.inc.h"
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
void (*loader_condwait_hook)(const LoaderCondWaitSummaryTest&)=nullptr;
#endif
// E is owned by the caller; take R then child.mutex, without callbacks or native-byte reads.
const char* SnapshotLoaderApr(LoaderAuthority& snapshot) {
 if(!Libs::LibAmpr::Ampr::AprGuestWritesForCapture(snapshot.operations,snapshot.operation_owners)) return "LOADER_LIVE_APR_UNPROVEN";
 for(const auto& [address,size]:snapshot.operations) if(!address || !size || !Common::GuestMemory::Valid(address,size)) return "LOADER_LIVE_APR_UNPROVEN";
 return nullptr;
}
struct LoaderReadiness {
 struct Child { uint64_t token,phase; const char* wait; };
 std::array<Child,kChildPlaces> children;
 size_t count=0;
 bool retry=false;
};
const char* QualifyLoaderCondWait(const RendezvousExclusive& rendezvous,LoaderAuthority& snapshot,LoaderReadiness* diagnosis=nullptr) {
 const char* readiness=nullptr;
 if(!rendezvous.held || rendezvous.neutral_release || !rendezvous.generation || !epoch_exclusive_guest || epoch_depth_guest || !g || g!=principal_guest || g->child || !g->running || g->call_depth!=1 || !first_principal_token || PthreadCurrentToken()!=first_principal_token) return "LOADER_LIVE_PRINCIPAL_REFUSED";
 if(g->exit_requested || !g->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || fiber_poisoned.load(std::memory_order_acquire) || g->exec_query_refused.load(std::memory_order_acquire)) return "LOADER_LIVE_CALLER_REFUSED";
 const auto principal=g->rendezvous_guest;
 if(!principal || principal.get()!=rendezvous_current || !g->ctx || !g->thread || !g->thread->CurrentFrame || principal->available.load(std::memory_order_acquire)!=1 || principal->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Native) || principal->token!=first_principal_token || !principal->incarnation || principal->context!=g->ctx.get() || principal->thread!=g->thread || g->thread->CTX!=g->ctx.get() || g->thread->CurrentFrame->Thread!=g->thread || !principal->native || !g->guest_thread || !pthread_equal(principal->native,pthread_self()) || !pthread_equal(g->guest_thread,pthread_self())) return "LOADER_LIVE_PRINCIPAL_IDENTITY_REFUSED";
 const auto* view=g->table_view.load(std::memory_order_acquire);
 if(!view || view->owner!=g || g->tables_dirty) return "LOADER_LIVE_TABLE_VIEW_REFUSED";
 uint64_t stack=0,size=0;
 if(!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size)) return "LOADER_LIVE_STACK_REFUSED";
 const auto& frame=g->thread->CurrentFrame->State;
 if(frame.gregs[REG_RSP]<stack || frame.gregs[REG_RSP]-stack>=size || !frame.fs_cached || !Common::GuestMemory::Valid(frame.fs_cached,1)) return "LOADER_LIVE_STACK_TCB_REFUSED";
 std::lock_guard registry(child_registry_mutex);
 if(pending_child || retiring_contexts.load(std::memory_order_acquire) || !create_cells_guest.empty() || first_stop_state.load(std::memory_order_acquire)) return "LOADER_LIVE_REGISTRY_REFUSED";
 if(children.size()!=rendezvous.members.size()) return "LOADER_LIVE_MEMBERS_REFUSED";
 snapshot.principal={principal->token,principal->incarnation,g->hle_calls,reinterpret_cast<uint64_t>(g),reinterpret_cast<uint64_t>(g->ctx.get()),reinterpret_cast<uint64_t>(g->thread),reinterpret_cast<uint64_t>(principal.get()),0,reinterpret_cast<uint64_t>(view),reinterpret_cast<uint64_t>(principal->native),principal->request.load(std::memory_order_acquire),principal->ack.load(std::memory_order_acquire),principal->release.load(std::memory_order_acquire),uint64_t(RendezvousPhase::Native),g->wait_handles};
 snapshot.owners.push_back(principal);
 principal_stack_guest=stack; principal_stack_size=size;
 for(const auto& [token,child]:children) {
  if(!child) return "LOADER_LIVE_CHILD_REFUSED";
  snapshot.owners.push_back(child);
  std::lock_guard lock(child->mutex);
  // Detach changes reaping only; a live detached child must satisfy the same rendezvous checks.
  if(!child->ready || !child->initialized || !child->start || child->abandon || child->finished || child->claimed || !child->usable_guest || child->retired_guest || child->exiting_guest || !child->state) return "LOADER_LIVE_CHILD_REFUSED";
  const auto* state=child->state.get(); const auto p=state->rendezvous_guest;
  if(!p || !state->ctx || !state->thread || !state->thread->CurrentFrame || !state->child || state->exit_requested || !state->stop_reason.empty() || state->active_fiber_guest || state->exec_query_refused.load(std::memory_order_acquire)) return "LOADER_LIVE_CHILD_STATE_REFUSED";
  if(!token || child->token!=token || p->token!=token || !p->incarnation || p->available.load(std::memory_order_acquire)!=1 || p->context!=state->ctx.get() || p->thread!=state->thread || state->thread->CTX!=state->ctx.get() || state->thread->CurrentFrame->Thread!=state->thread || !child->native || !p->native || !state->guest_thread || !pthread_equal(child->native,p->native) || !pthread_equal(child->native,state->guest_thread) || child->context_identity!=reinterpret_cast<uint64_t>(state->ctx.get()) || !child->creation_generation) return "LOADER_LIVE_CHILD_IDENTITY_REFUSED";
  const auto* child_view=state->table_view.load(std::memory_order_acquire);
  if(!child_view || child_view->owner!=state || state->tables_dirty) return "LOADER_LIVE_TABLE_VIEW_REFUSED";
  const auto duplicate=[&](const LoaderIdentity& row) { return token==row.token || p->incarnation==row.incarnation || reinterpret_cast<uint64_t>(state)==row.state || reinterpret_cast<uint64_t>(state->ctx.get())==row.context || reinterpret_cast<uint64_t>(state->thread)==row.thread || reinterpret_cast<uint64_t>(p.get())==row.participant || pthread_equal(p->native,reinterpret_cast<pthread_t>(row.native)); };
  if(duplicate(snapshot.principal) || std::any_of(snapshot.children.begin(),snapshot.children.end(),duplicate)) return "LOADER_LIVE_DUPLICATE_IDENTITY_REFUSED";
  const auto matches=[&](const auto& member) { return member.participant==p && member.token==token && member.incarnation==p->incarnation; };
  if(std::count_if(rendezvous.members.begin(),rendezvous.members.end(),matches)!=1) return "LOADER_LIVE_MEMBERS_REFUSED";
  const auto request=p->request.load(std::memory_order_acquire),ack=p->ack.load(std::memory_order_acquire),release=p->release.load(std::memory_order_acquire),phase=p->phase.load(std::memory_order_acquire),wait_origin=p->wait_release_hle.load(std::memory_order_acquire),sema_origin=p->sema_release_hle.load(std::memory_order_acquire);
  const auto sema_token=p->sema_release_token,sema_ticket=p->sema_release_ticket;
  if((wait_origin && sema_origin) || (p->native_wait_release && !wait_origin) || (sema_origin ? (!sema_token || !sema_ticket) : (sema_token || sema_ticket))) return "LOADER_LIVE_WAIT_ORIGIN_REFUSED";
  const auto origin=wait_origin ? wait_origin : sema_origin;
  const uint64_t wait_kind=wait_origin ? (p->native_wait_release ? 3 : 1) : sema_origin ? 2 : 0;
  const auto request_incarnation=p->request_incarnation.load(std::memory_order_acquire),incarnation=p->incarnation,generation=rendezvous.generation,hle=state->hle_calls;
  const unsigned failed=(unsigned(request_incarnation!=incarnation)<<0) | (unsigned((request & ~kRendezvousClaim)!=generation)<<1) | (unsigned(ack!=generation)<<2) | (unsigned(release==generation)<<3) | (unsigned(phase!=uint64_t(RendezvousPhase::Parked))<<4) | (unsigned(!origin)<<5) | (unsigned(origin!=hle)<<6);
  if((failed & 0xf) || (origin && (origin!=hle || phase!=uint64_t(RendezvousPhase::Parked))) || (!origin && phase!=uint64_t(RendezvousPhase::Guest) && phase!=uint64_t(RendezvousPhase::Parked))) {
   return "LOADER_LIVE_CONDWAIT_ACK_REFUSED";
  }
  if(diagnosis && !origin && diagnosis->count<diagnosis->children.size()) diagnosis->children[diagnosis->count++]={token,phase,p->released_hle_name};
  if(!state->running || state->call_depth!=1) {
   // A published child may be parked before Run can acquire E; release E so its first real wait can become ready.
   if(state->running || state->call_depth || state->hle_calls || state->completed_hle_calls || state->translations || !state->first_calls.empty() || origin || phase!=uint64_t(RendezvousPhase::Parked) || std::any_of(state->wait_handles.begin(),state->wait_handles.end(),[](uint64_t handle) { return handle!=0; })) return "LOADER_LIVE_CHILD_STATE_REFUSED";
   if(diagnosis) diagnosis->retry=true;
   return "LOADER_LIVE_CHILD_START_NOT_READY";
  }
  if(!origin) readiness="LOADER_LIVE_CONDWAIT_NOT_READY";
  if(!Common::GuestMemory::Valid(child->stack,child->stack_size) || (child->owns_stack && !Common::GuestMemory::Valid(child->mapping,child->mapping_size))) return "LOADER_LIVE_RESOURCE_REFUSED";
  for(unsigned i=0;i<4;++i) if((wait_kind==1 && !state->wait_handles[i]) || ((wait_kind==2 || wait_kind==3) && state->wait_handles[i]) || (state->wait_handles[i] && !Common::GuestMemory::Valid(state->wait_handles[i],i<2 ? 8u : 256u))) return "LOADER_LIVE_RESOURCE_REFUSED";
  snapshot.owners.push_back(p);
  snapshot.children.push_back({token,p->incarnation,origin,reinterpret_cast<uint64_t>(state),reinterpret_cast<uint64_t>(state->ctx.get()),reinterpret_cast<uint64_t>(state->thread),reinterpret_cast<uint64_t>(p.get()),child->creation_generation,reinterpret_cast<uint64_t>(child_view),reinterpret_cast<uint64_t>(p->native),request,ack,release,phase,state->wait_handles,wait_kind,sema_token,sema_ticket});
 }
 // Exact child/member bijection follows from equal counts, unique children/participants and one exact match each.
 // These helpers may retake child.mutex: all strict child checks above have already released it.
 const char* branch=nullptr; uint64_t token=0;
 if(const auto error=MembersStable(&branch,&token)) return error;
 if(const auto error=MembersEngine(g)) return error;
 if(const auto error=Inventory(&snapshot.inventory)) return error;
 for(const auto& entry:snapshot.inventory) if(!entry.resource || !entry.owner || entry.cls<1 || entry.cls>9 || !entry.address || !Common::GuestMemory::Valid(entry.address,entry.size)) return "LOADER_LIVE_INVENTORY_REFUSED";
 for(const auto& child:snapshot.children) for(unsigned i=0;i<4;++i) if(child.handles[i]) {
  if(std::count_if(snapshot.inventory.begin(),snapshot.inventory.end(),[&](const auto& e) { return e.cls==6 && e.owner==child.token && e.address==child.handles[i] && e.size==(i<2 ? 8u : 256u); })!=1) return "LOADER_LIVE_R6_REFUSED";
 }
 const auto exclude=[&](uint64_t address,uint64_t size) {
  if(!address || !size || !Common::GuestMemory::Valid(address,size)) return false;
  snapshot.excluded.emplace_back(address,size); return true;
 };
 const auto state_code=[&](const State& state) {
  if(!exclude(state.thunk_page,ThunkPageSize) || !exclude(state.done,16) || !exclude(state.error_trap,16)) return false;
  for(const auto& range:state.ranges) if(!exclude(range.base,range.size)) return false;
  return true;
 };
 if(!state_code(*g)) return "LOADER_LIVE_CODE_UNPROVEN";
 for(const auto& [token,child]:children) if(child->state && !state_code(*child->state)) return "LOADER_LIVE_CODE_UNPROVEN";
 if(const auto* error=SnapshotLoaderApr(snapshot)) return error;
 if(readiness) { if(diagnosis) diagnosis->retry=true; return readiness; }
 snapshot.qualified=true;
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
const char* CheckRuntimeModuleContexts(std::chrono::steady_clock::time_point until) {
 if(!g->initialized || !g->running || g->exit_requested || !g->stop_reason.empty() ||
    first_stop_state.load(std::memory_order_acquire) || fiber_poisoned.load(std::memory_order_acquire)) return "BOOT_MODULE_CONTEXT";
 if(!g->ctx || !g->thread || g->thread->CTX!=g->ctx.get()) return "BOOT_MODULE_EXEC_CONTEXT_PRINCIPAL";
 std::unique_lock registry(child_registry_mutex,std::defer_lock);
 if(until==std::chrono::steady_clock::time_point::max()) registry.lock();
 else if(!registry.try_lock_until(until) || std::chrono::steady_clock::now()>=until) return "RENDEZVOUS_REGISTRY_TIMEOUT";
 for(const auto& [token,child]:children) {
  if(child->retired_guest) continue;
  const auto* state=child->state.get();
  if(!state || !state->rendezvous_guest || !state->ctx || !state->thread || state->thread->CTX!=state->ctx.get()) return "BOOT_MODULE_EXEC_CONTEXT_CHILD";
 }
 return nullptr;
}
// The loader staged the principal's append-only tables and wrote the shared thunk bytes under this rendezvous.
const char* PublishLoaderCode(RendezvousExclusive& rendezvous,const TableReadView& prior,std::chrono::steady_clock::time_point until) {
 if(!rendezvous.held || rendezvous.retained_init || rendezvous.generation!=RendezvousExclusive::next_generation ||
    !epoch_exclusive_guest || epoch_depth_guest || g!=principal_guest || ReadStateTables()!=&prior || prior.owner!=g) return "BOOT_MODULE_PUBLICATION_AUTHORITY";
 std::unique_lock registry(child_registry_mutex,std::defer_lock);
 if(until==std::chrono::steady_clock::time_point::max()) registry.lock();
 else if(!registry.try_lock_until(until) || std::chrono::steady_clock::now()>=until) return "RENDEZVOUS_REGISTRY_TIMEOUT";
 if(pending_child || !create_cells_guest.empty() || g->imports.size()<prior.imports.size() || g->ranges.size()<prior.ranges.size()) return "BOOT_MODULE_PUBLICATION_PREIMAGE";
 const size_t imports_before=prior.imports.size(),ranges_before=prior.ranges.size();
 const auto import_equal=[](const Import& a,const Import& b) {
  return a.kind==b.kind && a.signature==b.signature && a.host_function==b.host_function && a.adapter==b.adapter && a.name==b.name && a.dbg_name==b.dbg_name;
 };
 const auto range_equal=[](const GuestRange& a,const GuestRange& b) { return a.base==b.base && a.size==b.size && a.module==b.module && a.live==b.live; };
 for(size_t i=0;i<imports_before;++i) if(prior.imports[i]!=&g->imports[i]) return "BOOT_MODULE_PUBLICATION_IMPORT_PREFIX";
 for(size_t i=0;i<ranges_before;++i) if(prior.ranges[i]!=&g->ranges[i]) return "BOOT_MODULE_PUBLICATION_RANGE_PREFIX";
 std::vector<State*> states{g};
 for(const auto& [token,child]:children) {
  if(child->retired_guest) continue;
  auto* const state=child->state.get();
  if(!state || !state->rendezvous_guest || state->active_fiber_guest || state->thunk_page!=g->thunk_page || state->tables_dirty ||
     state->imports.size()!=imports_before || state->ranges.size()!=ranges_before) return "BOOT_MODULE_PUBLICATION_CHILD";
  const auto& p=*state->rendezvous_guest;
  const auto claim=rendezvous.generation|kRendezvousClaim;
  const auto member=std::find_if(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.participant.get()==&p && m.token==token && m.incarnation==p.incarnation && p.token==token; });
  if(member==rendezvous.members.end() || p.request.load(std::memory_order_acquire)!=claim ||
     p.ack.load(std::memory_order_acquire)!=rendezvous.generation || p.release.load(std::memory_order_acquire)==rendezvous.generation) return "BOOT_MODULE_PUBLICATION_ACK";
  const auto* old=state->table_view.load(std::memory_order_acquire);
  if(!old || old->owner!=state || old->imports.size()!=imports_before || old->ranges.size()!=ranges_before) return "BOOT_MODULE_PUBLICATION_CHILD_VIEW";
  for(size_t i=0;i<imports_before;++i) if(old->imports[i]!=&state->imports[i] || !import_equal(state->imports[i],g->imports[i])) return "BOOT_MODULE_PUBLICATION_CHILD_IMPORT";
  for(size_t i=0;i<ranges_before;++i) if(old->ranges[i]!=&state->ranges[i] || !range_equal(state->ranges[i],g->ranges[i])) return "BOOT_MODULE_PUBLICATION_CHILD_RANGE";
  states.push_back(state);
 }
 for(size_t i=ranges_before;i<g->ranges.size();++i) {
  const auto& range=g->ranges[i];
  if(!range.base || !range.size || !range.live || range.module.empty() || !Common::GuestMemory::Valid(range.base,range.size)) return "BOOT_MODULE_PUBLICATION_NEW_RANGE";
#if defined(KYTY_FEX_GUEST)
  if(until==std::chrono::steady_clock::time_point::max()) AddAuthorityGuest(range.base,range.size,range.module);
  else if(!AddAuthorityUntil(range.base,range.size,range.module,until)) return "BOOT_MODULE_PUBLICATION_AUTHORITY_TIMEOUT";
#endif
 }
 if(until!=std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now()>=until) return "BOOT_MODULE_PUBLICATION_TIMEOUT";
 for(auto* state:states) {
  if(state!=g) {
   for(size_t i=imports_before;i<g->imports.size();++i) {
    auto entry=g->imports[i];
    entry.calls=0;
    if(!state->import_index.emplace(entry.name,i).second) return "BOOT_MODULE_PUBLICATION_IMPORT_INDEX";
    state->imports.push_back(std::move(entry));
   }
   for(size_t i=ranges_before;i<g->ranges.size();++i) state->ranges.push_back(g->ranges[i]);
   state->tables_dirty=true;
  }
  if(!SealStateTables(*state)) return "BOOT_MODULE_PUBLICATION_SEAL";
  const auto* view=state->table_view.load(std::memory_order_acquire);
  if(!view || view->owner!=state || view->imports.size()!=g->imports.size() || view->ranges.size()!=g->ranges.size()) return "BOOT_MODULE_PUBLICATION_READBACK";
 }
 const auto imports_added=g->imports.size()-imports_before;
 const auto ranges_added=g->ranges.size()-ranges_before;
 size_t invalidated=0;
 for(auto* state:states) {
  if((!imports_added && !ranges_added) || !state->exec_query_refused.load(std::memory_order_acquire)) continue;
  std::unique_lock lock(state->ctx->GetCodeInvalidationMutex(),std::try_to_lock);
  if(!lock.owns_lock()) return "BOOT_MODULE_EXEC_INVALIDATION_BUSY";
  const auto invalidate=[&](uint64_t address,uint64_t size) {
   state->ctx->InvalidateCodeBuffersCodeRange(address,size);
   state->ctx->InvalidateThreadCachedCodeRange(state->thread,address,size);
  };
  if(imports_added) invalidate(g->thunk_page+ThunkSlot*(imports_before+1),ThunkSlot*imports_added);
  for(size_t i=ranges_before;i<g->ranges.size();++i) invalidate(g->ranges[i].base,g->ranges[i].size);
  ++invalidated;
 }
 return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
// The production caller supplies exact PF_X extents from the adopted Program under the same retained authority.
const char* PublishLoaderCode(LoaderAuthority& authority,const std::vector<GuestRange>& ranges) {
 bool effect=false;
 try {
  if(!LoaderReadHeldGuest(authority) || ranges.empty()) return "LOADER_PUBLICATION_AUTHORITY";
  auto& rendezvous=*authority.rendezvous;
  const auto generation=rendezvous.generation;
  if(!generation || generation!=RendezvousExclusive::next_generation || rendezvous.retained_init) return "LOADER_PUBLICATION_GENERATION";
  const auto expired=[&]() { return std::chrono::steady_clock::now()>=std::min(authority.deadline,rendezvous.deadline); };
  if(expired()) return "LOADER_LIVE_DEADLINE";
  LoaderAuthority before;
  if(const auto* error=QualifyLoaderCondWait(rendezvous,before)) return error;
  const auto inventory_equal=[](const auto& a,const auto& b) {
   if(a.size()!=b.size()) return false;
   for(size_t i=0;i<a.size();++i) if(a[i].address!=b[i].address || a[i].size!=b[i].size || a[i].cls!=b[i].cls || a[i].owner!=b[i].owner || a[i].call!=b[i].call || std::string_view(a[i].resource)!=b[i].resource) return false;
   return true;
  };
  const auto same_resources=[&](const LoaderAuthority& a,const LoaderAuthority& b) { return inventory_equal(a.inventory,b.inventory) && a.operations==b.operations && a.owners==b.owners && a.operation_owners==b.operation_owners; };
  if(authority.principal!=before.principal || authority.children!=before.children || authority.excluded!=before.excluded || !same_resources(authority,before)) return "LOADER_PUBLICATION_REQUALIFY_CHANGED";
  if(before.children.size()!=live_children.load(std::memory_order_acquire)) return "LOADER_PUBLICATION_MEMBERS";
  for(const auto& row:before.children) if(row.request!=(generation|kRendezvousClaim) || row.ack!=generation || row.release==generation || row.phase!=uint64_t(RendezvousPhase::Parked) || row.wait_kind<1 || row.wait_kind>3) return "LOADER_PUBLICATION_MEMBERS";
  const auto* outer_import=g_current_import.load();
  const auto outer_frame=g->thread->CurrentFrame;
  std::array<unsigned char,sizeof(outer_frame->State)> outer_state;
  std::memcpy(outer_state.data(),&outer_frame->State,outer_state.size());
  const auto overlaps=[](uint64_t a,uint64_t n,uint64_t b,uint64_t m) { return a<=b ? b-a<n : a-b<m; };
  for(size_t i=0;i<ranges.size();++i) {
   const auto& r=ranges[i];
   if(!r.base || !r.size || r.size>UINT64_MAX-r.base || !Common::GuestMemory::Valid(r.base,r.size) || r.module.empty() || !r.live || r.translations || r.first_block) return "LOADER_PUBLICATION_RANGE";
   for(size_t j=0;j<i;++j) if(overlaps(r.base,r.size,ranges[j].base,ranges[j].size)) return "LOADER_PUBLICATION_OVERLAP";
   if(!LoaderReadAllows(authority,r.base,r.size)) return "LOADER_PUBLICATION_EXCLUDED";
  }
  struct PreparedState {
   State* state;
   const TableReadView* old;
   decltype(g->thread->CurrentFrame) frame;
   std::vector<GuestRange> additions;
   std::unique_ptr<TableReadView> view;
   const TableReadView* published=nullptr;
  };
  std::vector<PreparedState> states;
  states.reserve(before.children.size()+1);
  const auto prepare=[&](const LoaderIdentity& row) -> bool {
   auto* state=reinterpret_cast<State*>(row.state);
   const auto* old=reinterpret_cast<const TableReadView*>(row.view);
   if(!state || !old || old->owner!=state || old->generation==UINT64_MAX || old!=state->table_view.load(std::memory_order_acquire) || state->tables_dirty || old->imports.size()!=state->imports.size() || old->ranges.size()!=state->ranges.size()) return false;
   for(size_t i=0;i<old->imports.size();++i) if(old->imports[i]!=&state->imports[i]) return false;
   for(size_t i=0;i<old->ranges.size();++i) if(old->ranges[i]!=&state->ranges[i]) return false;
   states.push_back({state,old,state->thread->CurrentFrame,ranges,std::make_unique<TableReadView>()});
   auto& item=states.back();
   item.view->imports.reserve(old->imports.size()); item.view->ranges.reserve(old->ranges.size()+ranges.size());
   state->table_views.reserve(state->table_views.size()+1);
   return true;
  };
  if(!prepare(before.principal)) return "LOADER_PUBLICATION_TABLE";
  for(const auto& row:before.children) if(!prepare(row)) return "LOADER_PUBLICATION_TABLE";
  auto expected_excluded=before.excluded;
  for(size_t i=0;i<states.size();++i) for(const auto& r:ranges) expected_excluded.emplace_back(r.base,r.size);
  std::sort(expected_excluded.begin(),expected_excluded.end());
  size_t authority_count=0; uint64_t authority_generation=0;
  {
   // Same E -> registry -> deferred order as AddGuestCode; no qualifier runs while registry is held.
   std::lock_guard registry(child_registry_mutex);
   {
    std::lock_guard deferred(deferred_mutex);
    if(ranges.size()>UINT64_MAX-next_gen || ranges.size()>authority_guest.max_size()-authority_guest.size()) return "LOADER_PUBLICATION_AUTHORITY_CAPACITY";
    for(const auto& r:ranges) for(const auto& a:authority_guest) if(overlaps(r.base,r.size,a.base,a.size)) return "LOADER_PUBLICATION_AUTHORITY_OVERLAP";
    authority_count=authority_guest.size(); authority_generation=next_gen;
    authority_guest.reserve(authority_count+ranges.size());
   }
   if(expired() || generation!=rendezvous.generation || generation!=RendezvousExclusive::next_generation) return "LOADER_PUBLICATION_GENERATION";
   effect=true; // AddAuthorityGuest may allocate a module string after changing its generation: never unwind from here.
   for(const auto& r:ranges) AddAuthorityGuest(r.base,r.size,r.module);
   for(auto& item:states) {
    for(auto& r:item.additions) item.state->ranges.push_back(std::move(r));
    item.state->tables_dirty=true;
    item.published=item.view.get();
    if(!SealStateTables(*item.state,std::move(item.view))) _exit(77);
   }
  }
  for(const auto& item:states) {
   const auto* view=item.state->table_view.load(std::memory_order_acquire);
   if(item.state->thread->CurrentFrame!=item.frame || view!=item.published || view->owner!=item.state || view->generation!=item.old->generation+1 || view->imports!=item.old->imports || view->ranges.size()!=item.old->ranges.size()+ranges.size() || item.state->tables_dirty) _exit(77);
   for(size_t i=0;i<item.old->ranges.size();++i) if(view->ranges[i]!=item.old->ranges[i]) _exit(77);
   for(size_t i=0;i<ranges.size();++i) {
    const auto* r=view->ranges[item.old->ranges.size()+i]; const auto& expected=ranges[i];
    if(r!=&item.state->ranges[item.old->ranges.size()+i] || r->base!=expected.base || r->size!=expected.size || r->module!=expected.module || !r->live || r->translations || r->first_block) _exit(77);
   }
  }
  {
   std::lock_guard deferred(deferred_mutex);
   if(authority_guest.size()!=authority_count+ranges.size() || next_gen!=authority_generation+ranges.size()) _exit(77);
   for(size_t i=0;i<ranges.size();++i) {
    const auto& a=authority_guest[authority_count+i]; const auto& r=ranges[i];
    if(a.base!=r.base || a.size!=r.size || a.module!=r.module || a.gen!=authority_generation+i+1 || !a.live || a.pins) _exit(77);
   }
  }
  LoaderAuthority after;
  if(g_current_import.load()!=outer_import || g->thread->CurrentFrame!=outer_frame || std::memcmp(outer_state.data(),&outer_frame->State,outer_state.size())!=0) _exit(77);
  if(expired() || generation!=rendezvous.generation || generation!=RendezvousExclusive::next_generation || QualifyLoaderCondWait(rendezvous,after)) _exit(77);
  auto expected_principal=before.principal;
  auto expected_children=before.children;
  expected_principal.view=reinterpret_cast<uint64_t>(states[0].published);
  for(size_t i=0;i<expected_children.size();++i) expected_children[i].view=reinterpret_cast<uint64_t>(states[i+1].published);
  auto actual_excluded=after.excluded;
  std::sort(actual_excluded.begin(),actual_excluded.end());
  if(after.principal!=expected_principal || after.children!=expected_children || actual_excluded!=expected_excluded || !same_resources(before,after)) _exit(77);
  // Replace snapshots only; retain the original owning rendezvous and its request/ACK generation.
  authority.principal=after.principal;
  authority.children=std::move(after.children); authority.owners=std::move(after.owners);
  authority.inventory=std::move(after.inventory); authority.operations=std::move(after.operations);
  authority.operation_owners=std::move(after.operation_owners); authority.excluded=std::move(after.excluded);
  authority.qualified=after.qualified;
  return nullptr;
 } catch(...) { if(effect) _exit(77); return "LOADER_PUBLICATION_ALLOCATION_REFUSED"; }
}
#endif
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
thread_local LoaderAuthority* loader_hook_authority=nullptr;
thread_local const PreparedModule* loader_hook_candidate=nullptr;
#endif
#endif
bool LoaderObservationDisposable() {
#if defined(KYTY_FEX_TEST_HOOKS)
 return loader_condwait_hook==nullptr;
#else
 return true;
#endif
}
const char* LoaderObservation(LoaderAuthority& authority) {
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 struct RestoreReturnPhase {
  LoaderAuthority& authority;
  RendezvousPhase phase;
  ~RestoreReturnPhase() {
   if(authority.rendezvous && authority.rendezvous->held) { authority.rendezvous->release_phase=phase; authority.rendezvous->previous_phase=uint64_t(phase); }
  }
 } restore_return_phase{authority,authority.rendezvous ? static_cast<RendezvousPhase>(authority.rendezvous->previous_phase) : RendezvousPhase::Guest};
 const auto owner=g;
 const auto* context=g->ctx.get();
 const auto thread=g->thread;
 const auto frame=thread->CurrentFrame;
 const auto participant=g->rendezvous_guest;
 const auto import=g_current_import.load();
 auto sequence=g->hle_calls;
 FEXCore::Core::CPUState frame_state;
 std::memcpy(&frame_state,&frame->State,sizeof(frame_state));
 std::array<unsigned char,sizeof(frame->SynchronousFaultData)> frame_fault;
 std::memcpy(frame_fault.data(),&frame->SynchronousFaultData,frame_fault.size());
 const auto* view=g->table_view.load(std::memory_order_acquire);
 const bool disposable=LoaderObservationDisposable();
 const auto call_valid=[&]() { return !(g!=owner || g->ctx.get()!=context || g->thread!=thread || thread->CurrentFrame!=frame || g->rendezvous_guest!=participant || g->hle_calls!=sequence || g_current_import.load()!=import || g->table_view.load(std::memory_order_acquire)!=view || std::memcmp(&frame->State,&frame_state,sizeof(frame_state))!=0 || std::memcmp(&frame->SynchronousFaultData,frame_fault.data(),frame_fault.size())!=0 || !import || import->dbg_name!="Sysmodule::SysmoduleLoadModule" || import->name!="g8cM39EUZ6o[Sysmodule_v1][Sysmodule_v1.1][Func]" || import->kind!=ImportKind::Hle || !import->host_function || !import->adapter || !import->signature || !import->signature->arguments || !HleContractMatches(import->dbg_name,import->signature) || !HleSimpleBindingMatches(import->dbg_name,import->signature) || import->signature->adapter!=reinterpret_cast<HleAdapterFn>(import->adapter) || uint16_t(frame->State.gregs[REG_RDI])!=0x115); };
 const auto terminal=[&](const char* reason) noexcept -> const char* {
  if(disposable) {
   try { Trace("STOP LOADER_INSTALL_FAILED reason=%s resume=0",reason ? reason : "unknown"); } catch(...) {}
   _exit(77);
  }
  if(authority.rendezvous && authority.rendezvous->held) {
   try { Trace("LOADER_READINESS_TERMINAL generation=%llu reason=%s held=1",(unsigned long long)authority.rendezvous->generation,reason); } catch(...) {}
   return reason;
  }
  try { Trace("LOADER_READINESS_TERMINAL generation=0 reason=%s held=0",reason); } catch(...) {}
  _exit(10);
 };
 try {
  if(!authority.rendezvous) return terminal("LOADER_LIVE_AUTHORITY_UNAVAILABLE");
  for(;;) {
   if(std::chrono::steady_clock::now()>=authority.deadline) return terminal("LOADER_LIVE_DEADLINE");
   if(!call_valid()) return terminal("LOADER_LIVE_CALL_IDENTITY_REFUSED");
   LoaderReadiness diagnosis;
   const auto error=QualifyLoaderCondWait(*authority.rendezvous,authority,&diagnosis);
   if(!error) break;
   if(!diagnosis.retry) return terminal(error);
   for(size_t i=0;i<diagnosis.count;++i) {
    const auto& child=diagnosis.children[i];
    EpochPoint(24,child.token,reinterpret_cast<uint64_t>(child.wait)); // Diagnostic emitted under E, outside R.
   }
   authority.qualified=false;
   authority.rendezvous->release_phase=RendezvousPhase::Parked;
   authority.rendezvous->previous_phase=uint64_t(RendezvousPhase::Parked);
   authority.rendezvous.reset();
   authority.principal={}; authority.children.clear(); authority.owners.clear(); authority.inventory.clear(); authority.operations.clear(); authority.operation_owners.clear(); authority.excluded.clear();
   const auto now=std::chrono::steady_clock::now();
   if(now>=authority.deadline) return terminal("LOADER_LIVE_DEADLINE");
   std::this_thread::sleep_for(std::min(authority.deadline-now,std::chrono::steady_clock::duration(std::chrono::milliseconds(1))));
   if(std::chrono::steady_clock::now()>=authority.deadline) return terminal("LOADER_LIVE_DEADLINE");
   authority.rendezvous.emplace();
   if(const auto refusal=authority.rendezvous->Acquire(false,authority.deadline,/*sample_active_code=*/false,/*loader_install=*/true)) return terminal(refusal);
  }
  size_t cond_count=0,sema_count=0,native_wait_count=0;
  for(const auto& row:authority.children) {
   cond_count+=row.wait_kind==1; sema_count+=row.wait_kind==2; native_wait_count+=row.wait_kind==3;
   Trace("LOADER_WAIT_OWNER token=%llx state=%llx context=%llx thread=%llx participant=%llx creation=%llu view=%llx native=%llx handles=%llx,%llx,%llx,%llx",(unsigned long long)row.token,(unsigned long long)row.state,(unsigned long long)row.context,(unsigned long long)row.thread,(unsigned long long)row.participant,(unsigned long long)row.creation,(unsigned long long)row.view,(unsigned long long)row.native,(unsigned long long)row.handles[0],(unsigned long long)row.handles[1],(unsigned long long)row.handles[2],(unsigned long long)row.handles[3]);
  }
  // E remains held, R/child are gone. Preparation owns bytes/exports; never consume it as a module.
#if defined(KYTY_FEX_GUEST)
  const char* error=nullptr; const auto* mounted=Libs::Sysmodule::NativeModulePath(0x115);
  if(!mounted) return terminal("LOADER_OLD_DATA_CANDIDATE_PATH");
  auto* linker=Common::Singleton<RuntimeLinker>::Instance();
  if(std::chrono::steady_clock::now()>=authority.deadline) return terminal("LOADER_LIVE_DEADLINE");
  std::unique_ptr<PreparedModule> test_candidate;
  auto* candidate=linker->RetainedCandidate(Libs::LibKernel::FileSystem::GetRealFilename(mounted));
#if defined(KYTY_FEX_TEST_HOOKS)
  if(!disposable) { test_candidate=linker->PrepareModule(Libs::LibKernel::FileSystem::GetRealFilename(mounted),&error); candidate=test_candidate.get(); }
#endif
  if(disposable) {
   const int service=Libs::Sysmodule::BeginLoaderModule();
   if(service<0) return terminal("LOADER_SERVICE_INITIALIZING");
   if(service==1) return nullptr;
  }
  if(!candidate) return terminal(error ? error : "LOADER_OLD_DATA_PREPARATION_REFUSED");
  if(disposable) {
#if defined(KYTY_FEX_GUEST)
   auto& bindings=linker->CandidatePlan(*candidate);
   const auto* refusal=linker->PreflightCandidateBindings(authority,*candidate,authority.deadline,bindings);
   if(refusal) return terminal(refusal);
   if(const auto* why=linker->ValidateLoaderModule(authority,*candidate,bindings)) return terminal(why);
   // Adoption destroys the candidate plan, so keep the verified relocation count now.
   const auto relocation_count=bindings.total;
   namespace M=Libs::LibKernel::Memory;
   struct VmPublicationCapture {
    LoaderIdentity principal;
    std::vector<LoaderIdentity> children;
    std::vector<std::shared_ptr<const void>> owners;
    std::vector<const FEXCore::Core::CpuStateFrame*> frames;
    uint64_t domain=0,rendezvous=0,vm=0,principal_vm=0;
   };
   const auto initial=[&]() {
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(!registry.owns_lock()) { terminal("LOADER_VM_REGISTRY_BUSY"); _exit(77); }
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) { terminal("LOADER_VM_MEMORY_BUSY"); _exit(77); }
    VmPublicationCapture snapshot{authority.principal,authority.children,authority.owners,{},Common::GuestMemory::DomainToken(),authority.rendezvous->generation,M::VmGeneration(),g->vm_generation_guest};
    const bool sole_boot_principal=snapshot.children.empty() && children.empty() && !creation_generation && !retiring_contexts.load(std::memory_order_acquire);
    if(!snapshot.vm || (snapshot.principal_vm!=snapshot.vm && !sole_boot_principal)) { terminal("LOADER_VM_INITIAL_GENERATION"); _exit(77); }
    for(const auto& row:snapshot.children) {
     const auto found=children.find(row.token);
     if(found==children.end() || !found->second || found->second->retired_guest) { terminal("LOADER_VM_INITIAL_MEMBER"); _exit(77); }
     const auto* state=found->second->state.get();
     if(!state || reinterpret_cast<uint64_t>(state)!=row.state || !state->thread || !state->thread->CurrentFrame || state->vm_generation_guest!=snapshot.vm) { terminal("LOADER_VM_INITIAL_WITNESS"); _exit(77); }
     snapshot.frames.push_back(state->thread->CurrentFrame);
    }
    return snapshot;
   }();
   const auto& initial_principal=initial.principal;
   const auto& initial_children=initial.children;
   const auto& initial_owners=initial.owners;
   const auto domain=initial.domain,rendezvous_generation=initial.rendezvous,initial_vm=initial.vm;
   // Called only under E/R/G; never re-enters the registry or reads a retired FEX context.
   const auto check_vm_members=[&]() -> const char* {
    const auto& r=*authority.rendezvous;
    if(!LoaderReadHeldGuest(authority) || !call_valid() || std::chrono::steady_clock::now()>=authority.deadline || !r.held || r.neutral_release || !epoch_exclusive_guest || epoch_depth_guest || !rendezvous_generation || r.generation!=rendezvous_generation || r.generation!=RendezvousExclusive::next_generation) return "LOADER_VM_AUTHORITY";
    if(!domain || domain!=Common::GuestMemory::DomainToken() || pending_child || retiring_contexts.load(std::memory_order_acquire) || !create_cells_guest.empty() || first_stop_state.load(std::memory_order_acquire) || fiber_poisoned.load(std::memory_order_acquire)) return "LOADER_VM_DOMAIN_REGISTRY";
    if(authority.owners!=initial_owners || children.size()!=initial_children.size() || r.members.size()!=initial_children.size()) return "LOADER_VM_MEMBERS";
    const auto stable=[](const LoaderIdentity& a,const LoaderIdentity& b) { return a.token==b.token && a.incarnation==b.incarnation && a.state==b.state && a.context==b.context && a.thread==b.thread && a.participant==b.participant && a.creation==b.creation && a.native==b.native; };
    if(!stable(authority.principal,initial_principal) || authority.children.size()!=initial_children.size() || g!=principal_guest || g->exit_requested || !g->stop_reason.empty() || g->active_fiber_guest || g->exec_query_refused.load(std::memory_order_acquire) || participant.get()!=rendezvous_current || participant->token!=initial_principal.token || participant->incarnation!=initial_principal.incarnation || participant->context!=context || participant->thread!=thread || thread->CTX!=context || frame->Thread!=thread || participant->available.load(std::memory_order_acquire)!=1 || participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Native) || participant->request.load(std::memory_order_acquire)!=initial_principal.request || participant->ack.load(std::memory_order_acquire)!=initial_principal.ack || participant->release.load(std::memory_order_acquire)!=initial_principal.release || !pthread_equal(participant->native,reinterpret_cast<pthread_t>(initial_principal.native)) || g->vm_generation_guest!=initial.principal_vm) return "LOADER_VM_PRINCIPAL";
    for(size_t i=0;i<initial_children.size();++i) {
     const auto& row=initial_children[i];
     const auto found=children.find(row.token);
     if(found==children.end() || !found->second) return "LOADER_VM_CHILD_MISSING";
     const auto& child=found->second;
     if(child->retired_guest) return "LOADER_VM_CHILD_RETIRED";
     if(!stable(authority.children[i],row) || !child->ready || !child->initialized || !child->start || child->abandon || child->finished || child->claimed || !child->usable_guest || child->exiting_guest || !child->state || reinterpret_cast<uint64_t>(child->state.get())!=row.state || child->token!=row.token || child->context_identity!=row.context || child->creation_generation!=row.creation) return "LOADER_VM_CHILD_IDENTITY";
     const auto* state=child->state.get(); const auto p=state->rendezvous_guest;
     if(!p || reinterpret_cast<uint64_t>(p.get())!=row.participant || p->token!=row.token || p->incarnation!=row.incarnation || reinterpret_cast<uint64_t>(state->ctx.get())!=row.context || reinterpret_cast<uint64_t>(state->thread)!=row.thread || !state->thread || !state->thread->CurrentFrame || state->thread->CTX!=state->ctx.get() || state->thread->CurrentFrame->Thread!=state->thread || p->context!=state->ctx.get() || p->thread!=state->thread || !state->child || !state->running || state->call_depth!=1 || state->exit_requested || !state->stop_reason.empty() || state->active_fiber_guest || state->exec_query_refused.load(std::memory_order_acquire) || state->hle_calls!=row.sequence || state->vm_generation_guest!=initial_vm || !pthread_equal(child->native,reinterpret_cast<pthread_t>(row.native)) || !pthread_equal(p->native,child->native) || !pthread_equal(state->guest_thread,child->native)) return "LOADER_VM_CHILD_STATE";
     if(state->thread->CurrentFrame!=initial.frames[i]) return "LOADER_VM_CHILD_FRAME";
     if(std::count_if(r.members.begin(),r.members.end(),[&](const auto& m) { return m.participant==p && m.token==row.token && m.incarnation==row.incarnation; })!=1 || p->available.load(std::memory_order_acquire)!=1 || p->request_incarnation.load(std::memory_order_acquire)!=row.incarnation || p->request.load(std::memory_order_acquire)!=(r.generation|kRendezvousClaim) || p->ack.load(std::memory_order_acquire)!=r.generation || p->release.load(std::memory_order_acquire)!=row.release || row.release==r.generation || p->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Parked)) return "LOADER_VM_CHILD_ACK";
     if(row.wait_kind<1 || row.wait_kind>3 || p->native_wait_release!=(row.wait_kind==3) || p->wait_release_hle.load(std::memory_order_acquire)!=(row.wait_kind!=2 ? row.sequence : 0) || p->sema_release_hle.load(std::memory_order_acquire)!=(row.wait_kind==2 ? row.sequence : 0) || p->sema_release_token!=row.sema_token || p->sema_release_ticket!=row.sema_ticket) return "LOADER_VM_CHILD_ORIGIN";
    }
    return nullptr;
   };
   {
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(!registry.owns_lock()) return terminal("LOADER_VM_REGISTRY_BUSY");
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) return terminal("LOADER_VM_MEMORY_BUSY");
    if(M::VmGeneration()!=initial_vm) return terminal("LOADER_VM_INITIAL_GENERATION");
    if(const auto* why=check_vm_members()) return terminal(why);
   }
   refusal=linker->StagePreparedCandidate(authority,*candidate,bindings,authority.deadline);
   if(!refusal) refusal=linker->RelocatePreparedCandidate(authority,*candidate,bindings,authority.deadline);
   if(refusal) return terminal(refusal);
   LoaderOldDataPlan old_data;
   if(const auto* why=linker->PlanLoaderOldData(authority,*candidate,authority.deadline,old_data)) return terminal(why);
   Program* installed=nullptr;
   if(const auto* why=linker->AdoptPreparedCandidate(authority,*candidate,authority.deadline,installed)) return terminal(why);
   if(!installed || installed->load_count || installed->initialized || installed->initializing || installed->loader_managed) return terminal("LOADER_ADOPTED_STATE");
   installed->loader_managed=true; installed->initializing=true;
   if(const auto* why=linker->ProtectAdoptedCandidate(authority,installed,authority.deadline)) return terminal(why);
   std::vector<GuestRange> code;
   const auto* header=installed->elf->GetEhdr(); const auto* segments=installed->elf->GetPhdr();
   const auto module=Common::PathToString(installed->file_name.filename());
   for(uint16_t i=0;i<header->e_phnum;++i) {
    const auto& seg=segments[i];
    if(seg.p_memsz && (seg.p_type==PT_LOAD || seg.p_type==PT_OS_RELRO) && (seg.p_flags&PF_X)) code.push_back({installed->base_vaddr+seg.p_vaddr,seg.p_memsz,0,0,module});
   }
   if(const auto* why=PublishLoaderCode(authority,code)) return terminal(why);
   view=g->table_view.load(std::memory_order_acquire);
   if(!call_valid()) return terminal("LOADER_PUBLICATION_CALL_IDENTITY");
   if(const auto* why=linker->CommitLoaderOldData(authority,installed,authority.deadline,old_data)) return terminal(why);
   Libs::LibC::LoaderCxaSnapshot cxa;
   std::shared_ptr<const Libs::LibKernel::Memory::LoaderInitVm> vm;
   LoaderPthreadSnapshot pthread_before;
   // Use the verified relocation inventory as a work budget for destructor registrations.
   auto cxa_limit=relocation_count;
   if(const auto* why=Libs::LibC::BeginLoaderCxa(authority,cxa,cxa_limit)) return terminal(why);
   if(const auto* why=Libs::LibKernel::Memory::BeginLoaderInitVm(authority,vm,authority.deadline)) return terminal(why);
   if(const auto* why=BeginLoaderPthread(authority,pthread_before)) return terminal(why);
   const auto completed=g->completed_hle_calls;
   const auto call_hle=call_hle_guest;
   const auto returning=frame->ReturningStackLocation;
   const auto dispatch_limit=cxa_limit+4;
   if(sequence>UINT64_MAX-dispatch_limit || completed>UINT64_MAX-dispatch_limit) return terminal("LOADER_INIT_SEQUENCE_OVERFLOW");
   authority.rendezvous->retained_program=installed;
   authority.rendezvous->retained_cxa_limit=cxa_limit;
   if(const auto* why=authority.rendezvous->BeginRetainedInit(installed->base_vaddr)) return terminal(why);
   const auto result=Call(installed->base_vaddr+installed->dynamic_info->init_vaddr,{0,0,0},0,"module init");
   const auto& init_calls=authority.rendezvous->retained_calls;
   const uint64_t mutex_cell=authority.rendezvous->retained_pthread_cells[2];
   const auto entered=g->hle_calls-sequence, finished=g->completed_hle_calls-completed;
   const uint64_t cxa_count=init_calls[4], dispatch_count=cxa_count+4;
   Trace("LOADER_INIT_OBSERVED entered=%llu completed=%llu calls=%u,%u,%u,%u,%u mutex_cell=%llx",(unsigned long long)entered,(unsigned long long)finished,init_calls[0],init_calls[1],init_calls[2],init_calls[3],init_calls[4],(unsigned long long)mutex_cell);
   if(!result.returned || result.thread_exit || !result.reason.empty() || int32_t(result.rax)<0 || frame->ReturningStackLocation!=returning || entered!=dispatch_count || finished!=dispatch_count || cxa_count==0 || cxa_count>cxa_limit || !std::all_of(init_calls.begin(),init_calls.end()-1,[](unsigned calls) { return calls==1; })) return terminal("LOADER_INIT_RETURN");
   call_hle_guest=call_hle;
   if(const auto* why=authority.rendezvous->ReacquireRetainedInit()) return terminal(why);
   // Only this owner's exact successful dispatch delta is admitted; LoaderReadHeldGuest stays strict.
   sequence+=entered;
   authority.principal.sequence=sequence;
   // FEX's dynamic L1 lookup cache may resize during the init and Call keeps the live L1, so rebase only those two
   // JIT-internal fields; the rest of the outer frame stays byte-exact.
   frame_state.L1Pointer=frame->State.L1Pointer; frame_state.L1Mask=frame->State.L1Mask;
   if(const bool valid=call_valid();!valid || !LoaderReadHeldGuest(authority)) {
    // read_miss: first failing LoaderReadHeldGuest condition (LoaderReadMiss), 0 when only the call frame changed.
    // state_diff: offset of the first differing outer State byte (-1: none); view: table view republished.
    long long state_diff=-1;
    for(size_t i=0;i<sizeof(frame_state);++i) if(reinterpret_cast<const unsigned char*>(&frame->State)[i]!=reinterpret_cast<const unsigned char*>(&frame_state)[i]) { state_diff=(long long)i; break; }
    return terminal("LOADER_INIT_OUTER_FRAME");
   }
   LoaderAuthority after;
   if(const auto* why=QualifyLoaderCondWait(*authority.rendezvous,after)) return terminal(why);
   const auto same_inventory=[](const auto& a,const auto& b) {
    if(a.size()!=b.size()) return false;
    for(size_t i=0;i<a.size();++i) if(a[i].address!=b[i].address || a[i].size!=b[i].size || a[i].cls!=b[i].cls || a[i].owner!=b[i].owner || a[i].call!=b[i].call || std::string_view(a[i].resource)!=b[i].resource) return false;
    return true;
   };
   if(after.principal!=authority.principal || after.children!=authority.children || after.owners!=authority.owners || after.excluded!=authority.excluded || after.operations!=authority.operations || after.operation_owners!=authority.operation_owners || !same_inventory(after.inventory,authority.inventory)) return terminal("LOADER_INIT_GFINAL");
   std::vector<uint64_t> pages; uint64_t generation=0;
   if(const auto* why=Libs::LibKernel::Memory::VerifyLoaderInitVm(authority,vm,pages,generation,authority.deadline)) return terminal(why);
   uint64_t mutex_prefix=0; bool renderer=false;
   if(const auto* why=Libs::LibKernel::Memory::ReadLoaderMemory8(authority,mutex_cell,mutex_prefix,renderer)) return terminal(why);
   if(const auto* why=VerifyLoaderPthread(authority,pthread_before,pages,mutex_prefix)) return terminal(why);
   if(const auto* why=Libs::LibC::VerifyLoaderCxa(authority,cxa,installed->base_vaddr,installed->base_size,cxa_count)) return terminal(why);
   if(!call_valid() || std::chrono::steady_clock::now()>=authority.deadline) return terminal("LOADER_INIT_FINAL_IDENTITY");
   LoaderAuthority final_authority;
   if(const auto* why=QualifyLoaderCondWait(*authority.rendezvous,final_authority)) return terminal(why);
   if(final_authority.principal!=authority.principal || final_authority.children!=authority.children || final_authority.owners!=authority.owners || final_authority.excluded!=authority.excluded || final_authority.operations!=authority.operations || final_authority.operation_owners!=authority.operation_owners || !same_inventory(final_authority.inventory,authority.inventory)) return terminal("LOADER_VM_FINAL_AUTHORITY");
   {
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(!registry.owns_lock()) return terminal("LOADER_VM_REGISTRY_BUSY");
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) return terminal("LOADER_VM_MEMORY_BUSY");
    if(const auto* why=check_vm_members()) return terminal(why);
    const auto& r=*authority.rendezvous;
    if(!r.retained_init || r.retained_complete || retained_init_guest!=&r || retained_releasing || !RetainedInitOwner(r) || g->call_depth!=r.retained_depth || !generation || M::VmGeneration()!=generation) return terminal("LOADER_VM_FINAL_GENERATION");
    // All members and witnesses passed before the first publication; E/R/G cover the readback too.
    g->vm_generation_guest=generation;
    for(const auto& row:initial_children) children.find(row.token)->second->state->vm_generation_guest=generation;
    if(g->vm_generation_guest!=generation) return terminal("LOADER_VM_PRINCIPAL_READBACK");
    for(const auto& row:initial_children) if(children.find(row.token)->second->state->vm_generation_guest!=generation) return terminal("LOADER_VM_CHILD_READBACK");
   }
   Libs::Sysmodule::CompleteLoaderModule(installed);
   authority.rendezvous->CompleteRetainedInit();
   return nullptr;
#else
   return terminal("LOADER_INIT_CXA_UNAVAILABLE");
#endif
  }
  LoaderOldDataObservation observation;
  if(std::chrono::steady_clock::now()>=authority.deadline) return "LOADER_LIVE_DEADLINE";
  const char* terminal=linker->ObserveLoaderOldData(authority,*candidate,observation);
  for(const auto& row:observation.records) Trace("LOADER_OLD_DATA_READ program=%d table=%s index=%llu bit=%u offset=%llx type=%u symbol_type=%u bind=%u addend=%lld destination=%llx copied=%u preimage=%llx stub=%u current_provider=%u current_host=%u current_self=%u current=%llx candidate_provider=%u candidate_host=%u candidate_self=%u candidate_relative=%llx candidate_base=NOT_SELECTED",row.program_id,row.jmprela ? "JMPRELA" : "RELA",(unsigned long long)row.index,unsigned(row.bit),(unsigned long long)row.record.r_offset,row.record.GetType(),row.symbol.GetType(),row.symbol.GetBind(),(long long)row.record.r_addend,(unsigned long long)row.destination,unsigned(row.copied),(unsigned long long)row.preimage,unsigned(row.stub),unsigned(row.resolution.current.provider),unsigned(row.resolution.current.host),unsigned(row.resolution.current.bind_self),(unsigned long long)row.resolution.current.address,unsigned(row.resolution.with_candidate.provider),unsigned(row.resolution.with_candidate.host),unsigned(row.resolution.with_candidate.bind_self),(unsigned long long)row.resolution.with_candidate.candidate_relative);
  Trace("LOADER_OLD_DATA_TERMINAL reason=%s matches=%zu copies=%llu renderer=%u module_success=0",terminal,observation.records.size(),(unsigned long long)observation.copies,unsigned(observation.renderer));
  if(std::string_view(terminal)!="LOADER_OLD_DATA_OBSERVED" && std::string_view(terminal)!="LOADER_OLD_DATA_NO_MATCH") return terminal;
#else
  return terminal("LOADER_OLD_DATA_AUTHORITY_UNAVAILABLE");
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
  if(loader_condwait_hook) {
   LoaderCondWaitSummaryTest summary; summary.generation=authority.rendezvous->generation;
   const auto copy=[](const LoaderIdentity& r) { return LoaderCondWaitIdentityTest{r.token,r.incarnation,r.sequence,r.state,r.context,r.thread,r.participant,r.creation,r.view,r.native,r.request,r.ack,r.release,r.phase,r.handles,r.wait_kind,r.sema_token,r.sema_ticket}; };
   summary.principal=copy(authority.principal);
   for(const auto& child:authority.children) summary.children.push_back(copy(child));
   for(const auto& e:authority.inventory) ++summary.inventory_classes[e.cls-1];
#if defined(KYTY_FEX_GUEST)
   summary.loader_old_data=std::make_shared<LoaderOldDataObservation>(std::move(observation)); summary.observation=terminal;
   loader_hook_authority=&authority; loader_hook_candidate=candidate;
   struct ClearHook { ~ClearHook() { loader_hook_authority=nullptr; loader_hook_candidate=nullptr; } } clear_hook;
#endif
   loader_condwait_hook(summary);
   LoaderAuthority after;
   if(const auto* refusal=QualifyLoaderCondWait(*authority.rendezvous,after)) return refusal;
   if(authority.principal!=after.principal || authority.children!=after.children) return "LOADER_LIVE_REVALIDATION_REFUSED";
   return nullptr; // Only this structurally qualified test terminal can continue; no STOP is caught.
  }
#endif
#if defined(KYTY_FEX_GUEST)
  LoaderAuthority after;
  if(const auto* refusal=QualifyLoaderCondWait(*authority.rendezvous,after)) return refusal;
  if(authority.principal!=after.principal || authority.children!=after.children) return "LOADER_LIVE_REVALIDATION_REFUSED";
  return terminal; // Observation terminal, never a module success.
#else
  return "LOADER_OLD_DATA_AUTHORITY_UNAVAILABLE";
#endif
 } catch(const std::bad_alloc&) { return terminal("LOADER_LIVE_ALLOCATION_REFUSED"); }
 catch(...) { return terminal("LOADER_LIVE_OBSERVATION_EXCEPTION"); }
}
#endif

#if defined(KYTY_FEX_GUEST)
// Caller holds the acknowledged rendezvous, then the registry and memory guard.
const char* AdmitFiberTransaction(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,const char** branch,uint64_t stack,uint64_t stack_size) {
 const auto refuse=[&](const char* why) { *branch=why; return "CHILD_STATE_REFUSED"; };
 if(!epoch_exclusive_guest) return refuse("exclusive_epoch_absent");
 if(pending_child || !create_cells_guest.empty()) return refuse("pending_create");
 if(children.empty()) return g->child ? refuse("caller_absent") : AdmitFiberChild(ranges,token,branch);
 if(children.size()>kChildPlaces || retained_outputs_guest.size()>128) return refuse("inventory_bound");
 if(principal_guest && principal_guest->tls_ranges.size()>128) return refuse("principal_tls_bound");
 for(const auto& [id,c]:children) if(!c->retired_guest && c->state && c->state->tls_ranges.size()>128) return refuse("member_tls_bound");
 if(const char* error=MembersStable(branch,token)) return error;
 const uint64_t self=PthreadCurrentToken();
 const Child* caller=nullptr;
 if(g->child) {
  const auto member=children.find(self);
  if(member==children.end()) return refuse("caller_absent");
  caller=member->second.get();
  const auto* p=g->rendezvous_guest.get();
  if(caller->state.get()!=g || caller->token!=self || !caller->usable_guest || caller->retired_guest || caller->exiting_guest || !stack || !stack_size || caller->stack!=stack || caller->stack_size!=stack_size ||
     !g->ctx || !g->thread || g->thread->CTX!=g->ctx.get() || !g->thread->CurrentFrame || g->thread->CurrentFrame->Thread!=g->thread ||
     !p || p!=rendezvous_current || p->token!=self || !p->incarnation || p->available.load(std::memory_order_acquire)!=1 || p->context!=g->ctx.get() || p->thread!=g->thread ||
     !caller->native || !p->native || !g->guest_thread || !pthread_equal(caller->native,pthread_self()) || !pthread_equal(p->native,pthread_self()) || !pthread_equal(g->guest_thread,pthread_self())) return refuse("caller_identity");
  if(const char* error=MembersEngine(principal_guest)) return error;
 }
 std::vector<InventoryEntry> inventory;
 if(const char* error=Inventory(&inventory)) { *branch=unproven_branch; return error; }
 if(inventory.size()>4096) return refuse("entry_bound");
 const InventoryEntry* main_stack=nullptr;
 bool caller_stack=false,caller_mapping=false;
 for(const auto& e:inventory) {
  if(e.cls<1 || e.cls>9 || e.size>64*1024*1024) return refuse("resource_bound");
  if(e.cls==1) {
   if(main_stack || e.owner!=(caller ? first_principal_token : self) || std::string_view(e.resource)!="main_stack") return refuse("main_stack_identity");
   main_stack=&e;
   continue;
  }
  const char* resource=e.resource;
  if(caller && e.cls==4 && e.owner==self) {
   if(std::string_view(resource)=="stack") {
    if(caller_stack || e.address!=stack || e.size!=stack_size) return refuse("caller_stack_identity");
    caller_stack=true; resource="caller_stack";
   } else if(std::string_view(resource)=="stack_mapping") {
    if(caller_mapping || !caller->owns_stack || e.address!=caller->mapping || e.size!=caller->mapping_size) return refuse("caller_mapping_identity");
    caller_mapping=true; resource="caller_stack_mapping";
   }
  }
  ranges->push_back({e.address,e.size,resource});
 }
 if(!main_stack) return refuse("main_stack_absent");
 if(caller && (!caller_stack || caller_mapping!=caller->owns_stack)) return refuse("caller_stack_absent");
 ranges->push_back({main_stack->address,main_stack->size,"main_stack"});
 *token=caller ? self : children.begin()->first;
 return nullptr;
}
#endif
}
#if defined(KYTY_FEX_GUEST)
// Release only the outermost dispatch hold of this thread (BlockingHle names the callers). A nested dispatch, an
// exclusive holder (Create waiting for its own candidate) or a hold already released keeps E untouched.
void EpochBlockGuest::Release() { ReleaseImpl(0,0); }
void EpochBlockGuest::ReleaseNativeWait() { ReleaseImpl(0,0,true); }
void EpochBlockGuest::ReleaseSemaNull(uint64_t token,uint64_t ticket) { ReleaseImpl(token,ticket); }
void EpochBlockGuest::ReleaseImpl(uint64_t token,uint64_t ticket,bool native_wait) {
#if defined(KYTY_FEX_TEST_HOOKS)
 LockOrderCheck(4,"blocking_point");
#endif
 if(released || epoch_depth_guest!=1 || epoch_exclusive_guest || epoch_released_guest) return;
#if defined(KYTY_FEX_TEST_HOOKS)
 {
  std::lock_guard lock(misclassified_mutex);
  if(!misclassified_name.empty() && call_name!=nullptr && misclassified_name==call_name) {
   misclassified_name.clear();
   return;
  }
 }
#endif
 auto* participant=g ? g->rendezvous_guest.get() : nullptr;
 if(wait_release || sema_release || (participant && (participant->wait_release_hle.load(std::memory_order_acquire)!=0 || participant->sema_release_hle.load(std::memory_order_acquire)!=0 || participant->sema_release_token || participant->sema_release_ticket))) { Trace("STOP CONDWAIT_ORIGIN_ACTIVE"); _exit(10); }
 const auto* import=g_current_import.load(std::memory_order_acquire);
 bool qualified=g && g->child && g->running && g->ctx && g->thread && g->call_depth==1 && !g->exit_requested && g->stop_reason.empty() && first_stop_state.load(std::memory_order_acquire)==0 && participant && participant==rendezvous_current && participant->available.load(std::memory_order_acquire)==1 && participant->token!=0 && participant->token==PthreadCurrentToken() && participant->incarnation!=0 && participant->context==g->ctx.get() && participant->thread==g->thread && participant->native && g->guest_thread && pthread_equal(participant->native,pthread_self()) && pthread_equal(g->guest_thread,pthread_self()) && call_hle_guest!=0 && call_hle_guest==g->hle_calls && import && call_name && import->dbg_name==call_name;
#if defined(KYTY_FEX_GUEST)
 if(qualified && (g->active_fiber_guest || Libs::Fiber::HasActiveContext() || fiber_poisoned.load(std::memory_order_acquire))) qualified=false;
#endif
 if(qualified && native_wait) {
  // The exact dispatch bridge has validated its arguments and reached its E-released wait.
  wait_release=&participant->wait_release_hle; wait_hle=call_hle_guest;
  participant->native_wait_release=true;
  wait_release->store(wait_hle,std::memory_order_release);
 } else if(qualified) {
  uint64_t function=0; HleAdapterFn adapter=nullptr;
  if(import->dbg_name=="LibKernel::PthreadCondWait" && import->name=="WKAXJ4XBPQ4[libkernel_v1][libkernel_v1.1][Func]") {
   function=reinterpret_cast<uint64_t>(Libs::LibKernel::PthreadCondWait); adapter=HleRegisteredAdapter<"LibKernel::PthreadCondWait">(Libs::LibKernel::PthreadCondWait);
  } else if(import->dbg_name=="Posix::pthread_cond_wait" && (import->name=="Op8TBGY5KHg[Posix_v1][libkernel_v1.1][Func]" || import->name=="Op8TBGY5KHg[libkernel_v1][libkernel_v1.1][Func]")) {
   function=reinterpret_cast<uint64_t>(Libs::Posix::pthread_cond_wait); adapter=HleRegisteredAdapter<"Posix::pthread_cond_wait">(Libs::Posix::pthread_cond_wait);
  }
  const auto* signature=import->signature;
  const auto* expected=HleSignatureFor(Libs::LibKernel::PthreadCondWait);
  if(function && import->kind==ImportKind::Hle && import->host_function==function && import->adapter==reinterpret_cast<uint64_t>(adapter) && signature && signature->adapter==adapter && !signature->variadic && signature->count==2 && signature->arguments && HleSameType(signature->result,expected->result) && HleSameType(signature->arguments[0],expected->arguments[0]) && HleSameType(signature->arguments[1],expected->arguments[1]) && HleSimpleBindingMatches(import->dbg_name,signature)) {
   wait_release=&participant->wait_release_hle; wait_hle=call_hle_guest;
   wait_release->store(wait_hle,std::memory_order_release);
  }
 }
 if(qualified && token && ticket && import->dbg_name=="Semaphore::KernelWaitSema" && import->name=="Zxa0VhQVTsk[libkernel_v1][libkernel_v1.1][Func]") {
  const auto adapter=HleRegisteredAdapter<"Semaphore::KernelWaitSema">(Libs::LibKernel::Semaphore::KernelWaitSema);
  const auto* signature=import->signature;
  const auto* expected=HleSignatureFor(Libs::LibKernel::Semaphore::KernelWaitSema);
  if(import->kind==ImportKind::Hle && import->host_function==reinterpret_cast<uint64_t>(Libs::LibKernel::Semaphore::KernelWaitSema) && import->adapter==reinterpret_cast<uint64_t>(adapter) && signature && signature->adapter==adapter && !signature->variadic && signature->count==3 && signature->arguments && HleSameType(signature->result,expected->result) && HleSameType(signature->arguments[0],expected->arguments[0]) && HleSameType(signature->arguments[1],expected->arguments[1]) && HleSameType(signature->arguments[2],expected->arguments[2]) && HleContractMatches(import->dbg_name,signature) && HleSimpleBindingMatches(import->dbg_name,signature)) {
   sema_release=&participant->sema_release_hle; sema_hle=call_hle_guest; sema_token=token; sema_ticket=ticket;
   participant->sema_release_token=token; participant->sema_release_ticket=ticket;
   sema_release->store(sema_hle,std::memory_order_release);
  }
 }
 if(call_name && (std::string_view(call_name)=="LibKernel::PthreadCondWait" || std::string_view(call_name)=="Posix::pthread_cond_wait")) CondWaitPoint(true);
 if(participant) participant->released_hle_name=call_name;
 RendezvousPhaseSet(RendezvousPhase::Parked);
 EpochUnlockShared(); epoch_released_guest=true; released=true;
#if defined(KYTY_HLE_LEAF_FALLBACKS)
 ThreadModelReleased(); // Thread model: PERF thread_model waits= (no clock read when the model is off)
#endif
}
void EpochBlockGuest::Reacquire() {
 if(!released) return;
#if defined(KYTY_FEX_TEST_HOOKS)
 // Points 19/20 are CondWait; 26/27 cover the native waits. No product lock may cross E reacquisition.
 const bool native_wait=wait_release && rendezvous_current && rendezvous_current->native_wait_release;
 if(wait_release) EpochPoint(native_wait ? 26 : 19,reinterpret_cast<uint64_t>(wait_release),wait_hle);
#endif
#if defined(KYTY_HLE_LEAF_FALLBACKS)
 const int64_t asked_at=ThreadModelClock();
#endif
 EpochLockShared("wake",PthreadCurrentToken(),0);
#if defined(KYTY_HLE_LEAF_FALLBACKS)
 ThreadModelRetaken(call_name,asked_at);
#endif
 if(rendezvous_current) rendezvous_current->released_hle_name=nullptr;
 if(sema_release) {
  auto* p=g ? g->rendezvous_guest.get() : nullptr;
  if(!p || p!=rendezvous_current || sema_release!=&p->sema_release_hle || !sema_hle || !sema_token || !sema_ticket || p->wait_release_hle.load(std::memory_order_acquire)) { Trace("STOP SEMA_ORIGIN_OWNER"); _exit(10); }
  const auto current=sema_release->load(std::memory_order_acquire);
  const bool revoked=!current && !p->sema_release_token && !p->sema_release_ticket;
  if(!revoked && (current!=sema_hle || current!=g->hle_calls || p->sema_release_token!=sema_token || p->sema_release_ticket!=sema_ticket)) { Trace("STOP SEMA_ORIGIN_SEQUENCE"); _exit(10); }
  sema_release->store(0,std::memory_order_release); p->sema_release_token=0; p->sema_release_ticket=0;
  sema_release=nullptr; sema_hle=0; sema_token=0; sema_ticket=0;
 }
 if(wait_release) {
  if(g && g->rendezvous_guest && (g->rendezvous_guest->sema_release_hle.load(std::memory_order_acquire) || g->rendezvous_guest->sema_release_token || g->rendezvous_guest->sema_release_ticket)) { Trace("STOP CONDWAIT_ORIGIN_CONFLICT"); _exit(10); }
  if(!g || !g->rendezvous_guest || g->rendezvous_guest.get()!=rendezvous_current || wait_release!=&g->rendezvous_guest->wait_release_hle || !wait_hle) { Trace("STOP CONDWAIT_ORIGIN_OWNER"); _exit(10); }
  const auto current=wait_release->load(std::memory_order_acquire);
  if(current!=0 && current!=wait_hle) { Trace("STOP CONDWAIT_ORIGIN_SEQUENCE"); _exit(10); }
  wait_release->store(0,std::memory_order_release); g->rendezvous_guest->native_wait_release=false;
#if defined(KYTY_FEX_TEST_HOOKS)
  EpochPoint(native_wait ? 27 : 20,reinterpret_cast<uint64_t>(wait_release),wait_hle); // E restored, before any adapter copy/guest result.
#endif
  wait_release=nullptr; wait_hle=0;
 }
 epoch_released_guest=false; released=false;
 if(call_name && (std::string_view(call_name)=="LibKernel::PthreadCondWait" || std::string_view(call_name)=="Posix::pthread_cond_wait")) CondWaitPoint(false);
}
EpochBlockGuest::~EpochBlockGuest() { Reacquire(); }
namespace { thread_local std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> wait_memory; }
WaitSection::WaitSection() {
 // The principal too, so a child's output (Wait, Cancel, Join, Create, guard) never lands in its waiting cells.
 if(g==nullptr) return;
 child_registry_mutex.lock(); wait_memory.emplace(); held=true;
}
WaitSection::~WaitSection() {
 if(!held) return;
 wait_memory.reset(); child_registry_mutex.unlock();
}
void WaitSection::Publish(uint64_t cond,uint64_t mutex,uint64_t cond_prefix,uint64_t mutex_prefix) { if(held) g->wait_handles={cond,mutex,cond_prefix,mutex_prefix}; }
void WaitSection::Suspend() { if(held) { g->suspended_wait_handles=g->wait_handles; g->wait_handles={}; } }
void WaitSection::ClearSuspended() { if(held) g->suspended_wait_handles={}; }
void WaitSection::Retire() { if(held) g->wait_handles={}; }
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void AdmissionCauseHook(bool enabled) { admission_cause=enabled; }
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void EpochHook(void (*hook)(unsigned,uint64_t,uint64_t)) { epoch_hook=hook; }
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
void LoaderCondWaitHookForTest(void (*hook)(const LoaderCondWaitSummaryTest&)) { loader_condwait_hook=hook; }
#if defined(KYTY_FEX_GUEST)
LoaderOldDataObservation LoaderOldDataAgainForTest(const char** error) {
 LoaderOldDataObservation result;
 if(!loader_hook_authority || !loader_hook_candidate) { *error="LOADER_READ_AUTHORITY_REFUSED"; return result; }
 if(const auto* refusal=SnapshotLoaderApr(*loader_hook_authority)) { *error=refusal; return result; }
 *error=Common::Singleton<RuntimeLinker>::Instance()->ObserveLoaderOldData(*loader_hook_authority,*loader_hook_candidate,result);
 return result;
}
#endif
#endif
void CondWaitNativeForTest(uint64_t condition,uint64_t mutex) { EpochPoint(18,condition,mutex); }
CondWaitOriginTest CondWaitOriginForTest(uint64_t token) {
 CondWaitOriginTest result{};
 std::lock_guard registry(child_registry_mutex);
 if(children.size()!=2 || pending_child || retiring_contexts.load() || !g || g->child || g->running || g->exec_query_refused.load(std::memory_order_acquire)) return result;
 const auto found=children.find(token);
 if(found==children.end()) return result;
 const auto child=found->second;
 std::lock_guard lock(child->mutex);
 if(!child->ready || !child->initialized || !child->start || child->abandon || child->finished || child->claimed || child->detached_guest || !child->usable_guest || child->retired_guest || child->exiting_guest || !child->state) return result;
 auto* state=child->state.get();
 const auto p=state->rendezvous_guest;
 if(!p || state==g || state->ctx.get()==g->ctx.get() || state->thread==g->thread || p==g->rendezvous_guest || !state->child || !state->running || state->call_depth!=1 || state->exit_requested || !state->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || state->active_fiber_guest || fiber_poisoned.load(std::memory_order_acquire) || state->exec_query_refused.load(std::memory_order_acquire) || !state->ctx || !state->thread) return result;
 if(p->available.load(std::memory_order_acquire)!=1 || p->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Parked) || p->token!=token || child->token!=token || !p->incarnation || p->context!=state->ctx.get() || p->thread!=state->thread || state->thread->CTX!=state->ctx.get() || state->thread->CurrentFrame->Thread!=state->thread || !child->native || !p->native || !state->guest_thread || !pthread_equal(p->native,child->native) || !pthread_equal(p->native,state->guest_thread) || child->context_identity!=reinterpret_cast<uint64_t>(state->ctx.get()) || !child->creation_generation) return result;
 const auto* view=state->table_view.load(std::memory_order_acquire);
 if(!view || view->owner!=state || state->tables_dirty) return result;
 result.child=child; result.participant=p; result.token=token; result.incarnation=p->incarnation;
 result.sequence=p->wait_release_hle.load(std::memory_order_acquire); result.hle=state->hle_calls;
 result.state=reinterpret_cast<uint64_t>(state); result.context=reinterpret_cast<uint64_t>(state->ctx.get()); result.thread=reinterpret_cast<uint64_t>(state->thread); result.creation=child->creation_generation; result.handles=state->wait_handles;
 result.valid=result.sequence && result.sequence==result.hle && std::all_of(result.handles.begin(),result.handles.end(),[](uint64_t value) { return value!=0; });
 return result;
}
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void NativeWatchForTest(const char* name) { std::lock_guard lock(native_watch_mutex); native_watch=name; native_entries=0; }
uint64_t NativeEntriesForTest() { return native_entries.load(); }
void JoinHook(void (*hook)(unsigned point,uint64_t token)) { join_hook=hook; }
void UsleepHook(void (*hook)(unsigned point,uint64_t us)) { usleep_hook=hook; }
#endif
void StallContinueForTest(bool enabled) { stall_continue=enabled; }
void ContextCreateHook(void (*hook)(unsigned,uint64_t,uint64_t)) { context_create_hook=hook; }
MultiChildState MultiChildStateForTest() {
 std::lock_guard lock(child_registry_mutex);
 return {live_children.load(),usable_contexts.load(),retiring_contexts.load(),live_contexts.load(),pending_child ? 1u : 0u,retained_outputs_guest.size(),create_cells_guest.size(),jit_invalidations.load(),kChildPlaces};
}
// Same locks and order as an admitted operation (E shared by the caller's own context, registry, memory guard).
const char* InventoryDecisionForTest(unsigned op,uint64_t address,uint64_t size,unsigned* cls) {
 std::lock_guard lock(child_registry_mutex);
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 const InventoryEntry* hit=nullptr; *cls=0;
#if defined(KYTY_FEX_GUEST)
 if(op==OpAgcSetFlip) return InventorySetFlip(address,size,PthreadCurrentToken(),g->active_fiber_guest);
#endif
 const char* error=InventoryOutput(op,address,size,{},&hit);
 if(hit) *cls=hit->cls;
 return error;
}
void CreateCellForTest(uint64_t address) {
 std::lock_guard lock(child_registry_mutex);
 std::erase_if(create_cells_guest,[](const auto& c) { return c.tid==0; });
 if(address!=0) create_cells_guest.push_back({address,8,0,0,"create_output"});
}
void HoldRetiredForTest(uint64_t token) { std::lock_guard lock(retired_hold_mutex); retired_hold_token=token; retired_held=false; }
void ReleaseRetiredForTest() { { std::lock_guard lock(retired_hold_mutex); retired_hold_token=0; } retired_hold_cv.notify_all(); }
void ReadyDelayForTest(unsigned milliseconds) { ready_delay_ms=milliseconds; }
void MisclassifyForTest(const char* dbg_name) { std::lock_guard lock(misclassified_mutex); misclassified_name=dbg_name ? dbg_name : ""; }
uint64_t RetiredFexReadsForTest() { return retired_fex_reads.load(); }
LockOrder LockOrderForTest() { return {lock_checks.load(),lock_violations.load(),lock_violation_site.load()}; }
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void MprotectAdmissionMutation(unsigned mode) { mprotect_mutant=mode; }
uint64_t MprotectResourceForTest(size_t index) {
 std::lock_guard lock(child_registry_mutex);
 std::vector<Libs::LibKernel::Memory::FiberProtectedRange> resources; uint64_t token=0;
 if(AdmitFiberChild(&resources,&token) || token==0 || index>=resources.size()) return 0;
 return resources[index].address;
}
#endif
void RetainThreadTls(uint64_t address,uint64_t size,[[maybe_unused]] bool includes_tcb) {
 if(g==nullptr) return;
#if !defined(KYTY_FEX_GUEST)
 if(!g->child) return;
#endif
 std::lock_guard lock(child_registry_mutex);
 const auto found=std::find_if(g->tls_ranges.begin(),g->tls_ranges.end(),[&](const auto& r) { return r.address==address; });
 if(found==g->tls_ranges.end()) g->tls_ranges.push_back({address,size,"tls"});
 else if(found->size!=size) found->size=0;
#if defined(KYTY_FEX_GUEST)
 constexpr uint64_t page_size=0x4000;
 if(includes_tcb && address!=0 && address%page_size==0 && Common::GuestMemory::Valid(address,size)) {
  g->tcb_allocation={address,Common::AlignUp(size,page_size),"tcb"};
 }
#endif
}
// Frees a TLS block and withdraws it from child-private in one registry section (registry, then memory guard, as for errno): an
// inventory reader on another thread never meets a freed TLS range that is still listed, which it cannot query.
bool ReleaseThreadTls(uint64_t address,uint64_t size,bool (*free_guest)(uint64_t,uint64_t)) {
 std::lock_guard lock(child_registry_mutex); Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!free_guest(address,size)) return false;
 if(g==nullptr) return true;
#if !defined(KYTY_FEX_GUEST)
 if(!g->child) return true;
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->tcb_allocation.address==address) g->tcb_allocation.size=0;
#endif
 std::erase_if(g->tls_ranges,[&](const auto& r) { return r.address==address; });
 return true;
}
void SetCondWaitHandles(uint64_t cond,uint64_t mutex,uint64_t cond_prefix,uint64_t mutex_prefix) {
 if(g==nullptr || !g->child) return;
 std::lock_guard lock(child_registry_mutex);
 g->wait_handles={cond,mutex,cond_prefix,mutex_prefix};
}
void CondWaitPoint(bool waiting) {
#if defined(KYTY_FEX_GUEST)
 // Parked ACK does not suspend native polls; publish their accounting only while E is held.
 if(epoch_released_guest) {
#if defined(KYTY_FEX_TEST_HOOKS)
  if(!waiting) EpochPoint(6,PthreadCurrentToken(),0);
#endif
  return;
 }
#endif
 if(g==nullptr || !g->child) return;
#if defined(KYTY_FEX_TEST_HOOKS) && !defined(KYTY_FEX_GUEST)
 if(!waiting && child_point_hook) child_point_hook(2);
#endif
 std::unique_lock lock(child_registry_mutex);
 if(fiber_poisoned.load()) { Trace("POISONED_EXIT child_resume=0 principal_resume=0 mutated=unknown"); _exit(10); }
 const auto found=std::find_if(children.begin(),children.end(),[](const auto& entry) { return entry.second->state.get()==g; });
 if(found==children.end()) return;
 if(waiting) { found->second->fs_guest=g->thread->CurrentFrame->State.fs_cached; found->second->gs_guest=g->thread->CurrentFrame->State.gs_cached; }
#if defined(KYTY_FEX_GUEST) && !defined(KYTY_FEX_GUEST)
 // Single-child legacy wake retains its pending-creation barrier.
 if(!waiting && pending_child && pending_child.get()!=found->second.get()) {
  if(!pending_cv.wait_for(lock,std::chrono::seconds(2),[] { return !pending_child; })) { Trace("PENDING_WAKE_TIMEOUT"); _exit(10); }
 }
#endif
 found->second->quiescent_guest=waiting;
 lock.unlock();
#if defined(KYTY_FEX_TEST_HOOKS) && !defined(KYTY_FEX_GUEST)
 if(child_point_hook) child_point_hook(waiting ? 1 : 3);
#endif
}
#if defined(KYTY_FEX_TEST_HOOKS)
void ChildPointHook(void (*hook)(unsigned)) { child_point_hook=hook; }
void FinishHookForTest(void (*hook)()) { g->options.on_finish=hook; }
void CondWaitSignalPointForTest() {
 if(g==nullptr || !g->child) return;
 std::lock_guard lock(child_registry_mutex);
 const auto found=std::find_if(children.begin(),children.end(),[](const auto& entry) { return entry.second->state.get()==g; });
 if(found==children.end() || found->second->quiescent_guest) { Trace("SIGNAL_POINT_FAILED"); _exit(12); }
}
#endif
#endif
#if defined(KYTY_FEX_GUEST)
#include "fex/guestCreatePreflight.inc.h"
#endif

#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
bool RegistryProbeForTest(RegistryProbe* control,void (*unhold)()) {
 const int saved_errno=errno;
 if((registry_probe && registry_probe->hooks_live.load(std::memory_order_acquire)) || (control && (!unhold || registry_probe))) { errno=saved_errno; return false; }
 registry_probe=control; registry_probe_unhold=unhold; errno=saved_errno; return true;
}
#endif
const char* RendezvousForTest(void (*inside)(uint64_t)) { const int saved_errno=errno; const auto error=RendezvousForTestImpl(inside); errno=saved_errno; return error; }
uint64_t RendezvousGenerationForTest(uint64_t token,unsigned field) { return RendezvousGenerationForTestImpl(token,field); }
uint64_t RendezvousDeliveriesForTest() { return rendezvous_current ? rendezvous_current->deliveries.load(std::memory_order_acquire) : 0; }
bool RendezvousLateSignalForTest(uint64_t token) {
 std::lock_guard registry(child_registry_mutex);
 const auto it=children.find(token);
 if(it==children.end() || !it->second->state->rendezvous_guest) return false;
 auto& p=*it->second->state->rendezvous_guest;
 if(p.phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Finished) || p.available.load(std::memory_order_acquire)) return false;
 return pthread_kill(p.native,kRendezvousSignal)==0;
}
#endif
