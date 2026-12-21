// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
struct SemEnvelope { uint16_t magic,nameid; uint32_t has_waiters,count,flags; };
static_assert(sizeof(SemEnvelope)==16 && alignof(SemEnvelope)==4);
static_assert(offsetof(SemEnvelope,magic)==0 && offsetof(SemEnvelope,nameid)==2 && offsetof(SemEnvelope,has_waiters)==4 && offsetof(SemEnvelope,count)==8 && offsetof(SemEnvelope,flags)==12);
static_assert(sizeof(Libs::LibKernel::KernelTimespec)==16 && offsetof(Libs::LibKernel::KernelTimespec,tv_sec)==0 && offsetof(Libs::LibKernel::KernelTimespec,tv_nsec)==8);
struct SemaphoreGuest { std::mutex mutex; std::condition_variable cv; uint64_t generation=0; uint32_t count=0,waiters=0,users=0; };
std::mutex sem_registry;
std::unordered_map<uint64_t,std::shared_ptr<SemaphoreGuest>> semaphores_guest;
uint64_t sem_generation=0;
#if defined(KYTY_FEX_GUEST)
const char* CheckRetainedWaitOutput(uint64_t address,uint64_t size);
const char* SemCheckOutput(uint64_t address,uint64_t size) {
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpCancelOutput,address,size,{},&hit)) {
  if(hit) InventoryRefusal(OpCancelOutput,address,size,*hit);
  return error;
 }
 return nullptr;
}
#endif
// Common product lock order for guest memory and semaphore state:
// E (caller) -> child_registry_mutex (R) -> FiberMemoryGuard (G, recursive) -> sem_registry -> object->mutex.
struct SemGuard {
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry{child_registry_mutex,std::defer_lock};
#endif
#if defined(KYTY_FEX_GUEST)
 std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory;
#endif
 SemGuard() { Lock(); }
 void Lock() {
#if defined(KYTY_FEX_GUEST)
  registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  memory.emplace();
#endif
 }
 void Unlock() {
#if defined(KYTY_FEX_GUEST)
  memory.reset();
#endif
#if defined(KYTY_FEX_GUEST)
  registry.unlock();
#endif
 }
};
const char* SemCopy(uint64_t address,void* value,size_t size,bool write,RetainedOutput owner=RetainedOutput::Foreign) {
 uint64_t host=0; mach_vm_size_t copied=0;
 // The guarded transaction cannot wait for GPU publication, which may need R or G.
 if(!HlePointerForOutput(address,size,write,&host,owner,false)) return "MEMORY";
 if(write) return mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(value),mach_msg_type_number_t(size))==KERN_SUCCESS ? nullptr : "MEMORY_COPY";
 return mach_vm_read_overwrite(mach_task_self(),host,size,reinterpret_cast<mach_vm_address_t>(value),&copied)==KERN_SUCCESS && copied==size ? nullptr : "MEMORY_COPY";
}
const char* SemIdentity(uint64_t address,const SemaphoreGuest& object) {
 SemEnvelope envelope{}; if(const auto error=SemCopy(address,&envelope,16,false)) return error;
 return envelope.magic==0x09fa && envelope.nameid==object.generation && envelope.flags==0 ? nullptr : "IDENTITY_CHANGED";
}
// Caller holds SemGuard and either sem_registry (initializing) or object->mutex.
const char* SemMirror(uint64_t address,const SemaphoreGuest& object,bool initializing=false) {
 if(!initializing) {
#if defined(KYTY_FEX_GUEST)
  if(const auto error=CheckRetainedWaitOutput(address,sizeof(SemEnvelope))) return error;
#endif
  if(const auto error=SemIdentity(address,object)) return error;
 }
 SemEnvelope envelope{0x09fa,uint16_t(object.generation),object.waiters!=0,object.count,0};
 return SemCopy(address,&envelope,sizeof(envelope),true);
}
// A departure changes only has_waiters, and only on the last waiter.
const char* SemLeaveWait(uint64_t address,SemaphoreGuest& object) {
 assert(object.waiters!=0);
 if(--object.waiters!=0) return nullptr;
 if(g==nullptr) return "WAITER_MIRROR_CONTEXT";
 if(const auto error=SemIdentity(address,object)) return error;
 const uint64_t field=address+offsetof(SemEnvelope,has_waiters);
 uint32_t value=0;
#if defined(KYTY_FEX_GUEST)
 if(const auto error=CheckRetainedWaitOutput(field,sizeof(value))) return error;
#endif
 return SemCopy(field,&value,sizeof(value),true);
}
const char* SemResult(SysvCall& call,bool posix,int error) {
 if(posix && error!=0) { int32_t value=error; if(const auto refusal=SemCopy(g->errno_mapping+16,&value,4,true,RetainedOutput::Errno)) return refusal; }
 SetSysvResult(&call,error==0 ? 0 : posix ? -1 : int32_t(0x80020000u+uint32_t(error)));
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
struct SuspendedSemWait {
 bool active=false;
 uint64_t rip=0,rsp=0,address=0;
 std::shared_ptr<SemaphoreGuest> object;
 Libs::LibKernel::KernelTimespec abs_deadline{};
 std::chrono::steady_clock::time_point rel_deadline{};
};
thread_local SuspendedSemWait g_suspended_sem_wait{};
void AbandonSuspendedSemWait() {
 if(!g_suspended_sem_wait.active) return;
 auto saved=std::move(g_suspended_sem_wait);
 g_suspended_sem_wait={};
 const char* mirror_error=nullptr;
 {
  SemGuard mem_guard;
  std::lock_guard registry(sem_registry);
  std::lock_guard lock(saved.object->mutex);
  mirror_error=SemLeaveWait(saved.address,*saved.object);
  --saved.object->users;
 }
 if(mirror_error!=nullptr) {
  Trace("ABANDON_MIRROR_REFUSED address=%llx reason=%s",(unsigned long long)saved.address,mirror_error);
  RequestStop(std::string("ABANDON_MIRROR_REFUSED: ")+mirror_error);
 }
}
#endif
const char* SemaphoreCall(const Import& import,SysvCall& call) {
 const bool posix=import.dbg_name.starts_with("Posix::");
 const std::string operation=import.dbg_name.substr(posix ? 11 : 21);
 static const std::pair<const char*,const char*> ids[]={{"Posix::sem_init","pDuPEf3m4fI"},{"Posix::sem_destroy","cDW233RAwWo"},{"Posix::sem_wait","YCV5dGGBcCo"},{"Posix::sem_trywait","WBWzsRifCEA"},{"Posix::sem_reltimedwait_np","4SbrhCozqQU"},{"Posix::sem_timedwait","w5IHyvahg-o"},{"Posix::sem_post","IKP8typ0QUk"},{"Posix::sem_getvalue","Bq+LRV-N6Hk"},{"Semaphore::PthreadSemInit","GEnUkDZoUwY"},{"Semaphore::PthreadSemDestroy","Vwc+L05e6oE"},{"Semaphore::PthreadSemWait","C36iRE0F5sE"},{"Semaphore::PthreadSemTrywait","H2a+IN9TP0E"},{"Semaphore::PthreadSemTimedwait","fjN6NQHhK8k"},{"Semaphore::PthreadSemPost","aishVAiFaYM"},{"Semaphore::PthreadSemGetvalue","DjpBvGlaWbQ"}};
 bool exact=false; for(const auto& [name,nid]:ids) if(import.dbg_name==name && import.name.starts_with(std::string(nid)+"[")) exact=true;
 if(!exact) return "SEMAPHORE_NID";
 const auto is=[&](const char* a,const char* b) { return operation==a || operation==b; };
 const uint64_t address=call.gp[0]; uint64_t host=0;
#if defined(KYTY_FEX_GUEST)
 uint64_t cur_rip=0,cur_rsp=0;
 const bool has_identity=GuestWaitCurrentIdentity(&cur_rip,&cur_rsp);
#endif
 const char* preflight_error=nullptr;
 if(address%4!=0 || !HlePointer(address,16,true,&host)) preflight_error="MEMORY";
 else if(is("init","Init") && int32_t(call.gp[1])!=0) return posix ? "PSHARED_UNQUALIFIED" : "FLAG_UNQUALIFIED";
 else if(posix) preflight_error=ErrnoStorage(&host);
 if(preflight_error!=nullptr) {
#if defined(KYTY_FEX_GUEST)
  if(has_identity) AbandonSuspendedSemWait();
#endif
  return preflight_error;
 }
 if(is("init","Init")) {
  if(uint32_t(call.gp[2])>0x7fffffffu) return SemResult(call,posix,Libs::Posix::POSIX_EINVAL);
  if(!posix && call.gp[3]!=0) { bool ended=false; for(size_t i=0;i<32;++i) { char c=0; if(!Common::GuestMemory::Valid(call.gp[3],i+1)) return "NAME_MEMORY"; if(const auto error=SemCopy(call.gp[3]+i,&c,1,false)) return error; if(c==0) { ended=true; break; } } if(!ended) return "NAME_LIMIT"; }
  {
   SemGuard mem_guard;
#if defined(KYTY_FEX_GUEST)
   if(const auto error=SemCheckOutput(address,16)) return error;
#endif
   std::lock_guard registry(sem_registry);
   if(semaphores_guest.contains(address)) return "REINIT_LIVE";
   if(semaphores_guest.size()>=64 || sem_generation==UINT16_MAX) return "REGISTRY_EXHAUSTED";
   auto object=std::make_shared<SemaphoreGuest>(); object->generation=++sem_generation; object->count=uint32_t(call.gp[2]);
   if(const auto error=SemMirror(address,*object,true)) return error;
   semaphores_guest.emplace(address,object);
  }
  return SemResult(call,posix,0);
 }
 std::shared_ptr<SemaphoreGuest> object;
#if defined(KYTY_FEX_GUEST)
 SuspendedSemWait resumed{};
 if(has_identity && g_suspended_sem_wait.active &&
    g_suspended_sem_wait.rip==cur_rip && g_suspended_sem_wait.rsp==cur_rsp &&
    g_suspended_sem_wait.address==address && g_suspended_sem_wait.object) {
  resumed=std::move(g_suspended_sem_wait);
  g_suspended_sem_wait={};
  object=resumed.object;
 } else {
  if(has_identity && g_suspended_sem_wait.active) {
   AbandonSuspendedSemWait();
   if(!g->stop_reason.empty()) return g->stop_reason.c_str();
  }
#endif
  int32_t destroy_status=-1;
  {
   SemGuard mem_guard;
   SemEnvelope envelope{}; if(const auto error=SemCopy(address,&envelope,16,false)) return error;
#if defined(KYTY_FEX_GUEST)
   if(is("destroy","Destroy")) { if(const auto error=SemCheckOutput(address,16)) return error; }
#endif
   std::lock_guard registry(sem_registry);
   const auto found=semaphores_guest.find(address);
   if(found==semaphores_guest.end() || envelope.magic!=0x09fa || envelope.nameid!=found->second->generation || envelope.flags!=0) {
    destroy_status=Libs::Posix::POSIX_EINVAL;
   } else {
    object=found->second;
    if(is("destroy","Destroy")) {
     if(object->users!=0) {
      destroy_status=Libs::Posix::POSIX_EBUSY;
     } else {
      std::lock_guard lock(object->mutex);
      envelope={}; if(const auto error=SemCopy(address,&envelope,16,true)) return error;
      semaphores_guest.erase(found);
      destroy_status=0;
     }
    } else {
     ++object->users;
    }
   }
  }
  if(destroy_status>=0) return SemResult(call,posix,destroy_status);
#if defined(KYTY_FEX_GUEST)
 }
#endif
 struct User { std::shared_ptr<SemaphoreGuest> object; ~User() { if(object) { std::lock_guard lock(sem_registry); --object->users; } } } user{object};
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch_guest; // before mem_guard and object->mutex: E is dropped only around each sleep and retaken with neither held
#endif
 SemGuard mem_guard;
 std::unique_lock lock(object->mutex);
 if(const auto error=SemIdentity(address,*object)) {
#if defined(KYTY_FEX_GUEST)
  if(resumed.active) {
   if(const auto mirror_error=SemLeaveWait(address,*object)) return mirror_error;
  }
#endif
  return error;
 }
 if(is("getvalue","Getvalue")) {
  int32_t count=int32_t(object->count);
  lock.unlock();
  if(!HlePointerForOutput(call.gp[1],4,true,&host,RetainedOutput::Foreign,false)) return "OUTPUT_MEMORY";
#if defined(KYTY_FEX_GUEST)
  if(const auto error=SemCheckOutput(call.gp[1],4)) return error;
#endif
  if(const auto error=SemCopy(call.gp[1],&count,4,true)) return error;
  return SemResult(call,posix,0);
 }
 if(is("post","Post")) {
  if(object->count==0x7fffffffu) return SemResult(call,posix,Libs::Posix::POSIX_EOVERFLOW);
  ++object->count; if(const auto error=SemMirror(address,*object)) { --object->count; return error; }
  object->cv.notify_one(); return SemResult(call,posix,0);
 }
 const bool absolute=operation=="timedwait",relative=is("reltimedwait_np","Timedwait"),trywait=is("trywait","Trywait");
 Libs::LibKernel::KernelTimespec deadline{};
 const auto start=std::chrono::steady_clock::now();
 auto relative_end=start+std::chrono::microseconds(uint32_t(call.gp[1]));
#if defined(KYTY_FEX_GUEST)
 if(resumed.active) {
  deadline=resumed.abs_deadline;
  relative_end=resumed.rel_deadline;
 } else if(absolute) {
  if(const auto error=SemCopy(call.gp[1],&deadline,16,false)) return error;
 }
#else
 if(absolute) { if(const auto error=SemCopy(call.gp[1],&deadline,16,false)) return error; }
#endif
 bool clock_error=false;
 auto expired=[&]() { if(relative) return std::chrono::steady_clock::now()>=relative_end; if(!absolute) return false; timespec now{}; if(clock_gettime(CLOCK_REALTIME,&now)!=0) { clock_error=true; return false; } return now.tv_sec>deadline.tv_sec || (now.tv_sec==deadline.tv_sec && now.tv_nsec>=deadline.tv_nsec); };
 bool registered=false;
#if defined(KYTY_FEX_GUEST)
 registered=resumed.active;
#endif
 if(!registered) {
  if(object->count==0 && trywait) return SemResult(call,posix,Libs::Posix::POSIX_EAGAIN);
  if(object->count==0 && absolute && (deadline.tv_nsec<0 || deadline.tv_nsec>=1000000000)) return SemResult(call,posix,Libs::Posix::POSIX_EINVAL);
  const bool initial_expired=object->count==0 && expired(); if(clock_error) return "REALTIME_UNAVAILABLE";
  if(initial_expired) return SemResult(call,posix,Libs::Posix::POSIX_ETIMEDOUT);
  if(object->count==0) {
   ++object->waiters;
   if(const auto error=SemMirror(address,*object)) { --object->waiters; return error; }
   registered=true;
  }
 }
 if(registered) {
  const char* wait_error=nullptr;
  while(object->count==0) {
   if(g->exit_requested || !g->stop_reason.empty()) break;
   const bool timeout=expired();
   if(clock_error) { wait_error="REALTIME_UNAVAILABLE"; break; }
   if(timeout) break;
   if(first_stop_state.load(std::memory_order_acquire)==2) { wait_error="PROCESS_STOPPING"; break; }
   // The object lock only protects the sleep predicate while E, R and G are dropped.
   lock.unlock();
   mem_guard.Unlock();
#if defined(KYTY_FEX_GUEST)
   epoch_guest.Release();
#endif
   lock.lock();
   if(object->count==0) object->cv.wait_for(lock,std::chrono::milliseconds(10));
#if defined(KYTY_FEX_GUEST)
   const bool still_waiting=object->count==0;
#endif
   lock.unlock();
#if defined(KYTY_FEX_GUEST)
   const bool sig_interrupt=still_waiting && has_identity && GuestExceptionWaitInterruptPending();
   epoch_guest.Reacquire();
#endif
   mem_guard.Lock();
   lock.lock();
   if(!HlePointerForOutput(address,16,true,&host,RetainedOutput::Foreign,false)) { wait_error="MEMORY_CHANGED"; break; }
   if((wait_error=SemIdentity(address,*object))!=nullptr) break;
#if defined(KYTY_FEX_GUEST)
   if(sig_interrupt && object->count==0) {
    // Keep object->users and object->waiters pinned across the signal handler so the semaphore cannot be
    // destroyed/reinitialized with a new generation and abs_deadline is never re-read from guest memory.
    g_suspended_sem_wait={true,cur_rip,cur_rsp,address,object,deadline,relative_end};
    user.object.reset();
    MarkGuestWaitInterruptedForSignal();
    return nullptr;
   }
#endif
  }
  if(const auto error=SemLeaveWait(address,*object)) return error;
  if(wait_error!=nullptr) return wait_error;
  if(object->count==0) {
   if(g->exit_requested) return nullptr;
   if(!g->stop_reason.empty()) return g->stop_reason.c_str();
   return SemResult(call,posix,Libs::Posix::POSIX_ETIMEDOUT);
  }
 }
 --object->count; if(const auto error=SemMirror(address,*object)) { ++object->count; return error; }
 return SemResult(call,posix,0);
}
#endif
