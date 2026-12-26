// SPDX-License-Identifier: GPL-2.0-only
// Included in the FEX runtime after the kernel-sema create path. One process registry of kernel semaphores shared by the
// principal and every FEX child; tokens stay opaque (kernel-sema counter, never reused), never a native address.
// Semantics follow native semaphore.cpp: arrivals with enough tokens take them at once, zero-timeout waits time out
// before queueing, attr=1 queues FIFO while attr=0/2 queues by guest thread priority (lower value first, stable for
// equal priorities), Signal grants from the head of the queue and stops at the first waiter that needs more, Delete marks undecided
// waiters and drains them.
// Lock order: child_registry_mutex -> memory guard -> sema_registry_guest -> object mutex. Only the object mutex is
// released by a condition wait; no wait ever holds the other three.
#if defined(KYTY_FEX_GUEST)
struct SemaTicket { uint64_t ticket=0,tid=0; int32_t need=0,priority=700; unsigned state=0; }; // 0 queued 1 granted 2 cancelled 3 deleted 4 timed out 5 aborted
struct KernelSemaGuest {
 uint64_t token=0,seq=0; uint32_t attr=0,inside=0; int32_t initial=0,count=0,maximum=0; bool deleted=false;
 bool published=false; // guarded by sema_registry_guest: no lookup reaches the object before its Create committed
 std::array<char,256> name {};
 std::deque<SemaTicket*> queue;
 std::mutex mutex;
 std::condition_variable cv;
};
SemaRegistryMutex sema_registry_guest;
// Live objects keyed by their token. The bound is a host-resource guard, not a guest contract: the native Kyty path has
// none and no Orbis kernel limit is proven. A Delete frees its entry at once. 4096 entries cost about 2 MB of objects
// (plus at most one 4 KB queue block per object that ever queued a waiter), and a lookup no longer scans the capacity.
constexpr size_t kSemaCapacity=4096;
std::unordered_map<uint64_t,std::shared_ptr<KernelSemaGuest>> semas;
std::atomic<uint64_t> sema_ticket_guest{0};
#if defined(KYTY_FEX_TEST_HOOKS)
void (*sema_hook)(unsigned,uint64_t,uint64_t)=nullptr;
#endif
// Test points, called without any semaphore lock: 1 ticket queued (an event flag waiter counted: ticket 0), 2 waiter
// woken before its return (event flag: ticket 0), 3 Delete after its
// waiters were released and before draining them, 4 lazy errno page about to enter the memory transaction (no lock),
// 5 that page published (inside the transaction; the hook must not take a product lock).
void SemaPoint([[maybe_unused]] unsigned point,[[maybe_unused]] uint64_t token,[[maybe_unused]] uint64_t ticket) {
#if defined(KYTY_FEX_TEST_HOOKS)
 if(sema_hook) sema_hook(point,token,ticket);
#endif
}
constexpr int32_t SemaError(unsigned error) { return int32_t(0x80020000u+error); }
constexpr int32_t kSemaEsrch=SemaError(3),kSemaEacces=SemaError(13),kSemaEbusy=SemaError(16),kSemaEinval=SemaError(22),kSemaEtimedout=SemaError(60),kSemaEcanceled=SemaError(85);
// Caller holds sema_registry_guest.
std::shared_ptr<KernelSemaGuest> PublishedSema(uint64_t token) {
 const auto it=semas.find(token);
 return it!=semas.end() && it->second->published ? it->second : nullptr;
}
std::shared_ptr<KernelSemaGuest> FindSema(uint64_t token) {
 std::lock_guard lock(sema_registry_guest);
 return PublishedSema(token);
}
size_t LiveSemas() {
 std::lock_guard lock(sema_registry_guest);
 return semas.size();
}
// Called by Create before the output commit: the slot is reserved, the object stays invisible until PublishSema.
// A full registry refuses before any allocation; the output and every live object stay untouched.
const char* InsertSema(uint64_t token,uint32_t attr,int32_t init,int32_t maximum) {
 std::lock_guard lock(sema_registry_guest);
 if(semas.size()>=kSemaCapacity) return "REGISTRY_EXHAUSTED";
 auto s=std::make_shared<KernelSemaGuest>(); s->token=token; s->attr=attr; s->initial=s->count=init; s->maximum=maximum; s->seq=1;
 semas.emplace(token,std::move(s)); // kernel-sema counter tokens are never reused
 return nullptr;
}
// Rollback of a refused Create. The object was never published: a child that read the transient token got ESRCH from
// every operation and holds no reference, so removing the slot leaves no trace of it.
bool RemoveSema(uint64_t token) {
 std::lock_guard lock(sema_registry_guest);
 return semas.erase(token)!=0;
}
// After the successful commit only: the create witness (seq 1) precedes every operation on the object.
void PublishSema(uint64_t token,const std::array<char,256>& name) {
 std::lock_guard registry(sema_registry_guest);
 const auto it=semas.find(token);
 if(it==semas.end()) return;
 const auto s=it->second;
 std::lock_guard lock(s->mutex); s->name=name; s->published=true;
}
// One witness per linearization point (seq>0, under the object mutex) or per refusal before the lookup (seq=0).
void SemaEvent(const char* kind,uint64_t token,uint64_t seq,uint64_t ticket,int64_t arg,int64_t arg2,int32_t result,const KernelSemaGuest* s,const std::vector<uint64_t>& tickets={},uint32_t residual=0) {
}
// Lookup of a published object. A miss is witnessed under the registry lock, so in the trace the ESRCH line falls before
// the create line or after the delete line of that token, never inside the interval where the object is visible.
std::shared_ptr<KernelSemaGuest> LookupSema(const char* kind,uint64_t token,int64_t arg) {
 std::lock_guard lock(sema_registry_guest);
 if(auto s=PublishedSema(token)) return s;
 SemaEvent(kind,token,0,0,arg,0,kSemaEsrch,nullptr);
 return nullptr;
}
// Principal stack, recorded by the principal itself (Create, or any of its copies) under child_registry_mutex: a
// pthread stack lookup only sees the calling thread. A child may create an event flag: without a recorded principal stack
// its Create and copies are refused by name (PROCESS_REGISTRY_OUTPUT_CONTEXT_REFUSED).
uint64_t principal_stack_guest=0,principal_stack_size=0;
// Guest uint32 timeout/number: one short transaction per copy under the child registry and the memory guard, with the
// Create output guarantees and the known resources of every other context excluded: the other children, and for a
// child caller the principal stack, TLS and errno/localtime pages. Any pointer into them is refused by name; an
// inventory that cannot be proven refuses too. Taken before the object lock and released before any wait.
// range (test witness only): the inventoried resource that a refused address falls into, if any.
// Multi-child: op is the inventory operation of the copy (OpWaitRead Wait admission, which also inscribes wait-output in the same section,
// OpWaitWrite Wait residual, OpCancelOutput Cancel output); the historical checks keep priority (alignment, contexts), then the inventory.
static const char* SemaGuestBytesOnce(uint64_t address,void* value,uint64_t size,bool write,const char** range,[[maybe_unused]] unsigned op) {
 uint64_t own_stack=0,own_size=0;
 const bool own_known=!g->child && PthreadGuestStack(&own_stack,&own_size);
 std::lock_guard children(child_registry_mutex);
 if(own_known) { principal_stack_guest=own_stack; principal_stack_size=own_size; }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 std::vector<Libs::LibKernel::Memory::FiberProtectedRange> ranges;
 SemaChildRanges(g,&ranges);
 if(g->child && !SemaPrincipalRanges(principal_stack_guest,principal_stack_size,&ranges)) return "OUTPUT_CONTEXT_REFUSED";
#if defined(KYTY_FEX_GUEST)
 if(op!=0 && address%size==0) {
  const InventoryEntry* hit=nullptr;
  if(const char* error=InventoryOutput(op,address,size,ranges,&hit)) { if(hit) InventoryRefusal(op,address,size,*hit); return error; }
 }
#endif
 const char* error=size==8
  ? Libs::LibKernel::Memory::CopyKernelSemaU64(address,static_cast<uint64_t*>(value),write,IsGuestCodeOrThunk,ranges.data(),ranges.size())
  : Libs::LibKernel::Memory::CopyKernelSemaU32(address,static_cast<uint32_t*>(value),write,IsGuestCodeOrThunk,ranges.data(),ranges.size());
#if defined(KYTY_FEX_GUEST)
 if(op==OpWaitRead && error==nullptr) RetainOutput(address,call_hle_guest,size);
#endif
 if(range && error && std::string_view(error)=="OUTPUT_CONTEXT_REFUSED") for(const auto& r:ranges) if(Libs::LibKernel::Memory::CheckFiberRanges(address,size,&r,1)!=nullptr) { *range=r.resource; break; }
 return error;
}
static const char* SemaGuestBytes(uint64_t address,void* value,uint64_t size,bool write,const char** range=nullptr,unsigned op=0) {
 return SemaGuestBytesOnce(address,value,size,write,range,op);
}
const char* SemaGuestU32(uint64_t address,uint32_t* value,bool write,const char** range=nullptr,unsigned op=0) {
 return SemaGuestBytes(address,value,4,write,range,op);
}
const char* SemaGuestU64(uint64_t address,uint64_t* value,bool write,const char** range=nullptr,unsigned op=0) {
 return SemaGuestBytes(address,value,8,write,range,op);
}
enum class SemaOp { None, Wait, Signal, Poll, Cancel, Delete };
SemaOp SemaOperation(const std::string& name) {
 if(name=="Semaphore::KernelWaitSema") return SemaOp::Wait;
 if(name=="Semaphore::KernelSignalSema") return SemaOp::Signal;
 if(name=="Semaphore::KernelPollSema") return SemaOp::Poll;
 if(name=="Semaphore::KernelCancelSema") return SemaOp::Cancel;
 if(name=="Semaphore::KernelDeleteSema") return SemaOp::Delete;
 return SemaOp::None;
}
#if defined(KYTY_FEX_GUEST)
struct SuspendedSemaWait {
 bool active=false;
 uint64_t rip=0,rsp=0,token=0,out=0,retained_hle=0;
 int32_t need=0;
 uint32_t initial_timeout=0;
 std::shared_ptr<KernelSemaGuest> sema;
 std::shared_ptr<SemaTicket> ticket;
 std::chrono::steady_clock::time_point deadline{};
};
thread_local SuspendedSemaWait g_suspended_sema_wait{};
void AbandonSuspendedSemaWait() {
 if(!g_suspended_sema_wait.active) return;
 auto saved=std::move(g_suspended_sema_wait);
 g_suspended_sema_wait={};
 if(saved.sema && saved.ticket) {
  std::unique_lock lock(saved.sema->mutex);
  if(saved.ticket->state==0) {
   std::erase(saved.sema->queue,saved.ticket.get());
   saved.ticket->state=5;
  }
  if(saved.sema->inside>0) --saved.sema->inside;
  if(saved.sema->deleted && saved.sema->inside==0) saved.sema->cv.notify_all();
 }
 if(saved.retained_hle!=0) ReleaseOutput(saved.retained_hle);
}
#endif
const char* SemaWait(SysvCall& call) {
 const uint64_t token=call.gp[0],out=call.gp[2]; const int32_t need=int32_t(call.gp[1]);
 if(need<=0) { SemaEvent("wait-early",token,0,0,need,0,kSemaEinval,nullptr); SetSysvResult(&call,kSemaEinval); return nullptr; }
 uint32_t timeout=0;
#if defined(KYTY_FEX_GUEST)
 // wait-output lives from the admission copy to the end of this call's effect section (destructor under E, after the last copy).
 struct RetainedGuest { bool on=false; ~RetainedGuest() { if(on) ReleaseOutput(call_hle_guest); } } retained_guest;
 uint64_t cur_rip=0,cur_rsp=0;
 const bool has_identity=GuestWaitCurrentIdentity(&cur_rip,&cur_rsp);
 SuspendedSemaWait resumed{};
 if(has_identity && g_suspended_sema_wait.active &&
    g_suspended_sema_wait.rip==cur_rip && g_suspended_sema_wait.rsp==cur_rsp &&
    g_suspended_sema_wait.token==token && g_suspended_sema_wait.out==out &&
    g_suspended_sema_wait.need==need && g_suspended_sema_wait.sema && g_suspended_sema_wait.ticket) {
  resumed=std::move(g_suspended_sema_wait);
  g_suspended_sema_wait={};
  timeout=resumed.initial_timeout;
  if(resumed.retained_hle!=0) {
   RebindOutput(resumed.retained_hle,call_hle_guest);
   retained_guest.on=true;
  }
 } else {
  if(has_identity && g_suspended_sema_wait.active) AbandonSuspendedSemaWait();
  if(out!=0) {
   if(const char* error=SemaGuestU32(out,&timeout,false,nullptr,OpWaitRead)) return error;
   retained_guest.on=true;
  }
 }
 const auto s=resumed.active ? resumed.sema : LookupSema("wait-early",token,need);
#else
 if(out!=0) { if(const char* error=SemaGuestU32(out,&timeout,false)) return error; }
 const auto s=LookupSema("wait-early",token,need);
#endif
 if(!s) { SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(s->attr>2) return "ATTR_UNQUALIFIED";
 // Read the guest mirror priority (PthreadSetprio / attr, default 700) before s->mutex so registry_mutex never nests under it.
 const int32_t priority=s->attr==1 ? 0 : PthreadCurrentPriority();
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch_guest; // declared before the object lock: released only while sleeping, never retaken under it
#endif
 std::unique_lock lock(s->mutex);
 const auto start=std::chrono::steady_clock::now();
 auto deadline=start+std::chrono::microseconds(timeout);
 std::shared_ptr<SemaTicket> ticket;
#if defined(KYTY_FEX_GUEST)
 if(resumed.active) {
  ticket=resumed.ticket;
  deadline=resumed.deadline;
 } else {
#endif
  const auto immediate=[&](const char* kind,int32_t result) {
   SemaEvent(kind,token,++s->seq,0,need,0,result,s.get(),{},timeout); lock.unlock();
   // The kernel copies the timeout back unchanged when it does not sleep.
#if defined(KYTY_FEX_GUEST)
   // The call's effect (tokens taken, EACCES, EINVAL, ETIMEDOUT) is already decided: a refused copy is never an admission refusal.
   if(out!=0) { if(const char* error=SemaGuestU32(out,&timeout,true,nullptr,OpWaitWrite)) return AdmissionRefusal(error) ? "OUTPUT_CHANGED" : error; }
#else
   if(out!=0) { if(const char* error=SemaGuestU32(out,&timeout,true)) return error; }
#endif
   SetSysvResult(&call,result); return static_cast<const char*>(nullptr);
  };
  if(need>s->maximum) return immediate("wait-einval",kSemaEinval);
  if(s->deleted) return immediate("wait-deleted",kSemaEacces);
  if(s->count>=need) { s->count-=need; return immediate("wait-now",0); }
  if(out!=0 && timeout==0) return immediate("wait-timeout-now",kSemaEtimedout);
  ticket=std::make_shared<SemaTicket>();
  ticket->ticket=++sema_ticket_guest; ticket->tid=PthreadCurrentToken(); ticket->need=need; ticket->priority=priority;
  if(s->attr==1) {
   s->queue.push_back(ticket.get());
  } else {
   auto it=s->queue.begin();
   while(it!=s->queue.end() && (*it)->priority<=ticket->priority) ++it;
   s->queue.insert(it,ticket.get());
  }
  ++s->inside;
  SemaEvent("enqueue",token,++s->seq,ticket->ticket,need,out!=0 ? int64_t(timeout) : -1,0,s.get());
#if defined(KYTY_FEX_GUEST)
 }
#endif
 if(ticket->state==0) {
  lock.unlock();
#if defined(KYTY_FEX_GUEST)
  if(out==0) epoch_guest.ReleaseSemaNull(token,ticket->ticket); else epoch_guest.Release();
#endif
  SemaPoint(1,token,ticket->ticket); lock.lock();
  while(ticket->state==0) {
   const auto now=std::chrono::steady_clock::now();
   if(g->exit_requested || !g->stop_reason.empty()) { std::erase(s->queue,ticket.get()); ticket->state=5; SemaEvent("abort",token,++s->seq,ticket->ticket,need,0,0,s.get()); break; }
   if(out!=0 && now>=deadline) { std::erase(s->queue,ticket.get()); ticket->state=4; SemaEvent("timeout",token,++s->seq,ticket->ticket,need,0,0,s.get()); break; }
   // NULL means no requested bound; the slice only lets this thread observe its own exit request or a pending guest signal.
   s->cv.wait_for(lock,out!=0 ? std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10),deadline-now) : std::chrono::steady_clock::duration(std::chrono::milliseconds(10)));
#if defined(KYTY_FEX_GUEST)
   if(ticket->state==0 && has_identity && GuestExceptionWaitInterruptPending()) {
    // Keep the ticket queued, inside counted, and wait-output retained across the signal handler so FIFO/priority rank,
    // Cancel counts, Delete EACCES, and concurrent grants are never lost or altered.
    SemaEvent("signal-interrupt",token,++s->seq,ticket->ticket,need,out!=0 ? int64_t(timeout) : -1,0,s.get());
    lock.unlock();
    epoch_guest.Reacquire();
    g_suspended_sema_wait={true,cur_rip,cur_rsp,token,out,retained_guest.on ? call_hle_guest : 0,need,timeout,s,ticket,deadline};
    retained_guest.on=false;
    MarkGuestWaitInterruptedForSignal();
    return nullptr;
   }
#endif
  }
 }
 // The ticket left the queue for good: its state and the residual are final.
 const auto after_wait=std::chrono::steady_clock::now();
 const uint32_t residual=ticket->state==4 || after_wait>=deadline ? 0 : uint32_t(std::min<uint64_t>(timeout,uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(deadline-after_wait).count())));
 lock.unlock(); SemaPoint(2,token,ticket->ticket);
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Reacquire(); // effect section of the return: nothing held, then the residual copy (OpWaitWrite, own wait-output exempt)
#endif
 // The residual reaches the guest before the return witness, which is then the last act of the call.
 const char* error=ticket->state==5 ? "WAIT_ABORTED" : nullptr;
 if(!error && out!=0) { uint32_t value=residual;
#if defined(KYTY_FEX_GUEST)
  error=SemaGuestU32(out,&value,true,nullptr,OpWaitWrite);
  if(AdmissionRefusal(error)) error="OUTPUT_CHANGED"; // after the ticket left the queue: never class a
#else
  error=SemaGuestU32(out,&value,true);
#endif
 if(error && std::string_view(error)=="OUTPUT_MEMORY") error="OUTPUT_CHANGED"; }
 lock.lock();
 // Keep the ticket's decided result (granted, cancelled, deleted, timed out) even if Delete arrived after it left the queue.
 const int32_t result=ticket->state==1 ? 0 : ticket->state==2 ? kSemaEcanceled : ticket->state==3 ? kSemaEacces : kSemaEtimedout;
 if(!error) SetSysvResult(&call,result);
 --s->inside;
 SemaEvent(ticket->state==5 ? "abort-return" : error ? "return-refused" : "return",token,++s->seq,ticket->ticket,need,0,result,s.get(),{},residual);
 if(s->deleted && s->inside==0) s->cv.notify_all();
 lock.unlock();
 return error;
}
const char* SemaSignal(SysvCall& call) {
 const uint64_t token=call.gp[0]; const int32_t n=int32_t(call.gp[1]);
 if(n<=0) { SemaEvent("signal-early",token,0,0,n,0,kSemaEinval,nullptr); SetSysvResult(&call,kSemaEinval); return nullptr; }
 const auto s=LookupSema("signal-early",token,n);
 if(!s) { SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(s->attr>2) return "ATTR_UNQUALIFIED";
 std::vector<uint64_t> grants; int32_t result=0;
 std::unique_lock lock(s->mutex);
 if(s->deleted) result=kSemaEinval;
 else if(int64_t(s->count)+n>s->maximum) result=kSemaEinval;
 else {
  s->count+=n;
  // Walk the queue in order (FIFO for attr=1, priority-ordered for attr=0/2) and stop at the first ticket that needs more.
  for(auto it=s->queue.begin(); it!=s->queue.end(); ) {
   auto* ticket=*it;
   if(ticket->state!=0) { ++it; continue; }
   if(ticket->need>s->count) break;
   s->count-=ticket->need; ticket->state=1; grants.push_back(ticket->ticket); it=s->queue.erase(it);
  }
 }
 SemaEvent("signal",token,++s->seq,0,n,s->deleted ? 1 : 0,result,s.get(),grants);
 lock.unlock();
 if(!grants.empty()) s->cv.notify_all();
 SetSysvResult(&call,result);
 return nullptr;
}
const char* SemaPoll(SysvCall& call) {
 const uint64_t token=call.gp[0]; const int32_t n=int32_t(call.gp[1]);
 if(n<=0) { SemaEvent("poll-early",token,0,0,n,0,kSemaEinval,nullptr); SetSysvResult(&call,kSemaEinval); return nullptr; }
 const auto s=LookupSema("poll-early",token,n);
 if(!s) { SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(s->attr>2) return "ATTR_UNQUALIFIED";
 std::unique_lock lock(s->mutex);
 // Like native Poll (Wait with zero timeout), refuse deleted semaphores with EBUSY and take available tokens otherwise.
 int32_t result=0;
 if(n>s->maximum) result=kSemaEinval;
 else if(s->deleted) result=kSemaEbusy;
 else if(s->count>=n) s->count-=n;
 else result=kSemaEbusy;
 SemaEvent("poll",token,++s->seq,0,n,0,result,s.get());
 lock.unlock();
 SetSysvResult(&call,result);
 return nullptr;
}
const char* SemaCancel(SysvCall& call) {
 const uint64_t token=call.gp[0],out=call.gp[2]; const int32_t set=int32_t(call.gp[1]);
 uint32_t number=0;
#if defined(KYTY_FEX_GUEST)
 if(out!=0) { if(const char* error=SemaGuestU32(out,&number,false,nullptr,OpCancelOutput)) return error; }
#else
 if(out!=0) { if(const char* error=SemaGuestU32(out,&number,false)) return error; }
#endif
 const auto s=LookupSema("cancel-early",token,set);
 if(!s) { SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(s->attr>2) return "ATTR_UNQUALIFIED";
 std::vector<uint64_t> cancelled; int32_t result=0;
 std::unique_lock lock(s->mutex);
 if(set>s->maximum || s->deleted) result=kSemaEinval;
 else {
  s->count=set<0 ? s->initial : set;
  // Count only still-queued tickets (state==0) before purging the queue; inside stays for Delete drain only.
  for(auto* t:s->queue) {
   if(t->state==0) { t->state=2; cancelled.push_back(t->ticket); }
  }
  number=static_cast<uint32_t>(cancelled.size());
  s->queue.clear();
 }
 SemaEvent("cancel",token,++s->seq,0,set,result==0 ? int64_t(number) : -1,result,s.get(),cancelled);
 lock.unlock();
 if(!cancelled.empty()) s->cv.notify_all();
 if(result==0 && out!=0) { if(const char* error=SemaGuestU32(out,&number,true,nullptr,
#if defined(KYTY_FEX_GUEST)
  OpCancelOutput
#else
  0
#endif
  )) return std::string_view(error)=="OUTPUT_MEMORY"
#if defined(KYTY_FEX_GUEST)
   || AdmissionRefusal(error)
#endif
   ? "OUTPUT_CHANGED" : error; }
 SetSysvResult(&call,result);
 return nullptr;
}
const char* SemaDelete(SysvCall& call) {
 const uint64_t token=call.gp[0];
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch_guest; // released for the drain only (no lock held), taken back at the end of the call
#endif
 std::shared_ptr<KernelSemaGuest> s;
 std::vector<uint64_t> released;
 {
  // Removal and the delete witness share the registry lock: no lookup can interleave between them.
  std::lock_guard registry(sema_registry_guest);
  if(const auto it=semas.find(token); it!=semas.end() && it->second->published) {
   if(it->second->attr>2) return "ATTR_UNQUALIFIED";
   s=it->second; semas.erase(it);
  }
  if(!s) { SemaEvent("delete-early",token,0,0,0,0,kSemaEsrch,nullptr); SetSysvResult(&call,kSemaEsrch); return nullptr; }
  std::lock_guard lock(s->mutex);
  s->deleted=true;
  for(auto* t:s->queue) {
   if(t->state==0) { t->state=3; released.push_back(t->ticket); }
  }
  s->queue.clear();
  SemaEvent("delete",token,++s->seq,0,0,0,0,s.get(),released);
 }
 s->cv.notify_all();
 SemaPoint(3,token,0);
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Release();
 std::unique_lock lock(s->mutex);
 // Multi-child: the drain bound is a class c diagnostic (MULTI_CHILD_DRAIN_STALL), never a refusal of the call.
 { bool reported=false; while(!s->cv.wait_for(lock,kDiag,[&] { return s->inside==0; })) if(!reported) { lock.unlock(); StallGuest("DRAIN_STALL","drain",token,0,"waiters_inside"); reported=true; lock.lock(); } }
#else
 std::unique_lock lock(s->mutex);
 // The kernel waits for every waiter to leave; the bound turns a lost wakeup into a named stop instead of a hang.
 if(!s->cv.wait_for(lock,std::chrono::seconds(2),[&] { return s->inside==0; })) return "DELETE_DRAIN_TIMEOUT";
#endif
 SemaEvent("delete-done",token,++s->seq,0,0,0,0,s.get());
 lock.unlock();
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Reacquire();
#endif
 SetSysvResult(&call,int32_t(0));
 return nullptr;
}
const char* SemaCall(SemaOp op,const Import& import,SysvCall& call,[[maybe_unused]] uint64_t rsp) {
 static const std::pair<SemaOp,const char*> bindings[]={{SemaOp::Wait,"Zxa0VhQVTsk[libkernel_v1][libkernel_v1.1][Func]"},{SemaOp::Signal,"4czppHBiriw[libkernel_v1][libkernel_v1.1][Func]"},{SemaOp::Poll,"12wOHk8ywb0[libkernel_v1][libkernel_v1.1][Func]"},{SemaOp::Cancel,"4DM06U2BNEY[libkernel_v1][libkernel_v1.1][Func]"},{SemaOp::Delete,"R1Jvn8bSCW8[libkernel_v1][libkernel_v1.1][Func]"}};
 bool exact=false; for(const auto& [o,nid]:bindings) if(o==op && import.name==nid) exact=true;
 if(!exact) return "BINDING_REFUSED";
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 if(Libs::Fiber::HasActiveContext()) {
#if defined(KYTY_FEX_GUEST)
  if(g!=principal_guest || g->call_depth!=1 || !Libs::Fiber::fex_active_context || !g->active_fiber_guest) return "ACTIVE_FIBER_REFUSED";
  if(op==SemaOp::Wait) {
   // The host ticket can park this runner without a guest timeout copy or a fiber transfer.
   if(call.gp[2]!=0 || int32_t(call.gp[1])!=1 || epoch_depth_guest!=1 || epoch_exclusive_guest || epoch_released_guest || fiber_poisoned.load(std::memory_order_acquire)) return "ACTIVE_FIBER_REFUSED";
   std::lock_guard registry(child_registry_mutex);
   const auto fiber=fibers_guest.find(g->active_fiber_guest);
   const auto self=PthreadCurrentToken();
   if(fiber==fibers_guest.end() || fiber->second.owner!=self || fiber->second.runner!=self || fiber->second.size<sizeof(uint64_t) || rsp<fiber->second.stack || rsp-fiber->second.stack>fiber->second.size-sizeof(uint64_t)) return "ACTIVE_FIBER_REFUSED";
  } else if(op!=SemaOp::Signal) return "ACTIVE_FIBER_REFUSED";
#else
  return "ACTIVE_FIBER_REFUSED";
#endif
 }
 switch(op) {
  case SemaOp::Wait: return SemaWait(call);
  case SemaOp::Signal: return SemaSignal(call);
  case SemaOp::Poll: return SemaPoll(call);
  case SemaOp::Cancel: return SemaCancel(call);
  case SemaOp::Delete: return SemaDelete(call);
  default: return "BINDING_REFUSED";
 }
}
// EventFlag: records of their own under the registry lock, keyed by tokens of the kernel-sema counter, so no token names both
// kinds and every semaphore operation on an event flag token is ESRCH. A record keeps what native KernelEventFlagPrivate
// retains (name, attr, pattern, waiters, deleted) and is removed on Delete after draining waiters. Same host-resource
// bound as the semaphores, counted separately. Create, Wait, Set, Clear, Cancel and Delete use this record; Poll stays
// closed (PROCESS_REGISTRY_EVENTFLAG_UNQUALIFIED).
// Same lock order as the semaphores: child_registry_mutex -> memory guard -> sema_registry_guest -> object mutex; a Wait
// or Delete drain releases E and holds only the object mutex, which its condition wait releases.
struct EventFlagWaiter {
 uint64_t bits=0,result=0;
 uint32_t mode=0;
 int32_t priority=0;
 unsigned state=0; // 0 queued 1 met 2 cancelled 3 deleted 4 timed out 5 aborted
};
struct KernelEventFlagGuest {
 uint32_t attr=0,waiters=0; uint64_t bits=0,seq=0; // bits, waiters, queue, deleted and seq are guarded by mutex once published
 bool deleted=false;
 bool published=false; // guarded by sema_registry_guest
 std::array<char,256> name {};
 std::deque<EventFlagWaiter*> queue;
 std::mutex mutex;
 std::condition_variable cv;
};
bool EventFlagAttrAdmitted(uint32_t attr) {
 const uint32_t order=attr & 0x0fu,waiters_attr=attr & 0xf0u;
 return (attr & ~0x33u)==0 && order<=2 && waiters_attr!=0x30;
}
bool EventFlagMet(uint64_t pattern,uint64_t bits,uint32_t mode) {
 const uint32_t wait=mode & 0xfu;
 return wait==1 ? (pattern & bits)==bits : (pattern & bits)!=0;
}
uint64_t EventFlagCleared(uint64_t pattern,uint64_t bits,uint32_t mode) {
 const uint32_t clear=mode & 0xf0u;
 if(clear==0x10) return 0;
 if(clear==0x20) return pattern & ~bits;
 return pattern;
}
void EventFlagSetLocked(KernelEventFlagGuest& f,uint64_t set) {
 f.bits|=set;
 // Capture satisfaction and pre-clear pattern under the object mutex at Set time (native eventFlag.cpp semantics)
 // in queue order (FIFO or priority) so each released waiter's clear applies before testing the next waiter, and a
 // subsequent Clear before the waiter wakes or resumes from a signal handler cannot erase an already-granted wakeup.
 for(auto it=f.queue.begin();it!=f.queue.end();) {
  auto* w=*it;
  if(w->state!=0 || !EventFlagMet(f.bits,w->bits,w->mode)) { ++it; continue; }
  w->result=f.bits;
  f.bits=EventFlagCleared(f.bits,w->bits,w->mode);
  w->state=1;
  it=f.queue.erase(it);
 }
}
std::unordered_map<uint64_t,std::shared_ptr<KernelEventFlagGuest>> event_flags;
const char* InsertEventFlag(uint64_t token,uint32_t attr,uint64_t bits) {
 std::lock_guard lock(sema_registry_guest);
 if(event_flags.size()>=kSemaCapacity) return "EVENTFLAG_REGISTRY_EXHAUSTED";
 auto f=std::make_shared<KernelEventFlagGuest>(); f->attr=attr; f->bits=bits;
 event_flags.emplace(token,std::move(f));
 return nullptr;
}
bool RemoveEventFlag(uint64_t token) {
 std::lock_guard lock(sema_registry_guest);
 return event_flags.erase(token)!=0;
}
void PublishEventFlag(uint64_t token,const std::array<char,256>& name) {
 std::lock_guard lock(sema_registry_guest);
 if(const auto it=event_flags.find(token);it!=event_flags.end()) { it->second->name=name; it->second->published=true; }
}
size_t LiveEventFlags() {
 std::lock_guard lock(sema_registry_guest);
 return event_flags.size();
}
// A waiter keeps its own reference: a test drop or Delete of the record never frees it under a waiter.
std::shared_ptr<KernelEventFlagGuest> FindEventFlag(uint64_t token) {
 std::lock_guard lock(sema_registry_guest);
 const auto it=event_flags.find(token);
 return it!=event_flags.end() && it->second->published ? it->second : nullptr;
}
constexpr int32_t kSemaEperm=SemaError(1);
#if defined(KYTY_FEX_TEST_HOOKS)
std::atomic<bool> event_flag_abort{false};
#endif
// Process stop seen by a waiter: its own exit or stop, or the teardown owner (Finish, reached at the first stop of any
// thread, sets finish_owner before its _exit). A waiter that sees it leaves without effect, by name.
bool EventFlagStopping() {
#if defined(KYTY_FEX_GUEST)
 if(finish_owner.load(std::memory_order_acquire)) return true;
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
 if(event_flag_abort.load(std::memory_order_acquire)) return true;
#endif
 return g->exit_requested || !g->stop_reason.empty();
}
void EventFlagEvent(const char* kind,uint64_t token,uint64_t seq,uint64_t bits,uint32_t mode,int32_t result,const KernelEventFlagGuest* f,int64_t timeout=-1,uint32_t residual=0) {
}
// Set and Clear have no guest pointers. Keep dispatch E and serialize both updates with Wait under the object mutex.
const char* EventFlagUpdate(const Import& import,SysvCall& call,bool clear) {
 if(import.name!=(clear ? "7uhBFWRAS60[libkernel_v1][libkernel_v1.1][Func]" : "IOnSvHzqu6A[libkernel_v1][libkernel_v1.1][Func]")) return "EVENTFLAG_BINDING_REFUSED";
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
 const uint64_t token=call.gp[0],bits=call.gp[1];
 const auto f=FindEventFlag(token);
 if(!f) { EventFlagEvent(clear ? "clear-early" : "set-early",token,0,bits,0,kSemaEsrch,nullptr); SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(!EventFlagAttrAdmitted(f->attr)) return "EVENTFLAG_ATTR_UNQUALIFIED";
 int32_t result=0;
 {
  std::lock_guard lock(f->mutex);
  if(f->deleted) result=kSemaEsrch;
  else if(clear) f->bits&=bits;
  else EventFlagSetLocked(*f,bits);
  EventFlagEvent(clear ? "clear" : "set",token,++f->seq,bits,0,result,f.get());
 }
 if(!clear && result==0) {
#if defined(KYTY_FEX_GUEST)
#endif
  f->cv.notify_all();
 }
 SetSysvResult(&call,result);
 return nullptr;
}
// KernelWaitEventFlag(token, bits64, mode, result*, timeout*), native KernelEventFlagPrivate::Wait semantics: ESRCH,
// then EINVAL for no bits; EACCES if deleted; EPERM if a single-waiter flag already has a waiter; AND needs every bit,
// OR any; on success the clear mode applies (0x10 all, 0x20 the waited bits); multi-waiter attr 0x20 queues FIFO
// (low nibble 0/1) or by guest priority (low nibble 2, lower numeric value first, stable); optional result64 receives
// the pre-clear pattern on success, current pattern on timeout, or 0 on cancel/delete/EPERM; a timeout of 0 that is not
// met is ETIMEDOUT at once; residual (or unchanged timeout) is written back. Unsupported modes and attrs are refused by
// name before any effect. NULL timeout is unbounded; the 10 ms slice lets the waiter observe a stop or guest signal.
#if defined(KYTY_FEX_GUEST)
struct SuspendedEventFlagWait {
 bool active=false;
 uint64_t rip=0,rsp=0,token=0,bits=0,result_out=0,out=0,retained_hle=0;
 uint32_t mode=0,initial_timeout=0;
 std::shared_ptr<KernelEventFlagGuest> flag;
 std::shared_ptr<EventFlagWaiter> waiter;
 std::chrono::steady_clock::time_point deadline{},start{};
};
thread_local SuspendedEventFlagWait g_suspended_event_flag_wait{};
void AbandonSuspendedEventFlagWait() {
 if(!g_suspended_event_flag_wait.active) return;
 auto saved=std::move(g_suspended_event_flag_wait);
 g_suspended_event_flag_wait={};
 if(saved.flag) {
  std::unique_lock lock(saved.flag->mutex);
  if(saved.waiter && saved.waiter->state==0) {
   std::erase(saved.flag->queue,saved.waiter.get());
   saved.waiter->state=5;
  }
  if(saved.flag->waiters>0) --saved.flag->waiters;
  if(saved.flag->deleted && saved.flag->waiters==0) saved.flag->cv.notify_all();
 }
 if(saved.retained_hle!=0) ReleaseOutput(saved.retained_hle);
}
#endif
const char* EventFlagWait(const Import& import,SysvCall& call) {
 if(import.name!="JTvBflhYazQ[libkernel_v1][libkernel_v1.1][Func]") return "EVENTFLAG_BINDING_REFUSED";
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
 const uint64_t token=call.gp[0],bits=call.gp[1],result_out=call.gp[3],out=call.gp[4]; const uint32_t mode=uint32_t(call.gp[2]);
 uint32_t timeout=0;
#if defined(KYTY_FEX_GUEST)
 struct RetainedGuest { bool on=false; ~RetainedGuest() { if(on) ReleaseOutput(call_hle_guest); } } retained_guest;
 uint64_t cur_rip=0,cur_rsp=0;
 const bool has_identity=GuestWaitCurrentIdentity(&cur_rip,&cur_rsp);
 SuspendedEventFlagWait resumed{};
 if(has_identity && g_suspended_event_flag_wait.active &&
    g_suspended_event_flag_wait.rip==cur_rip && g_suspended_event_flag_wait.rsp==cur_rsp &&
    g_suspended_event_flag_wait.token==token && g_suspended_event_flag_wait.bits==bits &&
    g_suspended_event_flag_wait.mode==mode && g_suspended_event_flag_wait.result_out==result_out &&
    g_suspended_event_flag_wait.out==out &&
    g_suspended_event_flag_wait.flag && g_suspended_event_flag_wait.waiter) {
  resumed=std::move(g_suspended_event_flag_wait);
  g_suspended_event_flag_wait={};
  timeout=resumed.initial_timeout;
  if(resumed.retained_hle!=0) {
   RebindOutput(resumed.retained_hle,call_hle_guest);
   retained_guest.on=true;
  }
 } else if(has_identity && g_suspended_event_flag_wait.active) {
  AbandonSuspendedEventFlagWait();
 }
 const auto f=resumed.active ? resumed.flag : FindEventFlag(token);
#else
 const auto f=FindEventFlag(token);
#endif
 // Native validates the pattern (EINVAL) before the handle (ESRCH).
 if(bits==0) { EventFlagEvent("wait-early",token,0,bits,mode,kSemaEinval,nullptr); SetSysvResult(&call,kSemaEinval); return nullptr; }
 if(!f) { EventFlagEvent("wait-early",token,0,bits,mode,kSemaEsrch,nullptr); SetSysvResult(&call,kSemaEsrch); return nullptr; }
 const uint32_t wait=mode & 0xfu,clear=mode & 0xf0u;
 if((mode & ~0xffu)!=0 || (wait!=1 && wait!=2) || (clear!=0 && clear!=0x10 && clear!=0x20)) return "EVENTFLAG_MODE_UNQUALIFIED";
 if(!EventFlagAttrAdmitted(f->attr)) return "EVENTFLAG_ATTR_UNQUALIFIED"; // attr is immutable after Create
#if defined(KYTY_FEX_GUEST)
 if(!resumed.active) {
  if(result_out!=0) {
   uint64_t probe=0;
   if(const char* error=SemaGuestU64(result_out,&probe,false,nullptr,OpWaitRead)) return error;
   retained_guest.on=true;
  }
  if(out!=0) {
   if(const char* error=SemaGuestU32(out,&timeout,false,nullptr,OpWaitRead)) return error;
   retained_guest.on=true;
  }
 }
#else
 // Without the multi-child OpWaitRead reservation, Direct aliases of one physical cell are not checked: refuse the pair.
 // shortcut: refuses every wait with both result and timeout here; add a physical alias check if this path is ever used.
 if(result_out!=0 && out!=0) return "OUTPUT_PAIR_ALIAS_UNPROVEN";
 if(result_out!=0) { uint64_t probe=0; if(const char* error=SemaGuestU64(result_out,&probe,false)) return error; }
 if(out!=0) { if(const char* error=SemaGuestU32(out,&timeout,false)) return error; }
#endif
 // Read the guest mirror priority (PthreadSetprio / attr, default 700) before f->mutex so registry_mutex never nests under it.
 const int32_t priority=(f->attr & 0x02u)!=0 ? PthreadCurrentPriority() : 0;
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch_guest; // declared before the object lock: released only while sleeping, never retaken under it
#endif
 const auto copy_back_u64=[&](uint64_t value) -> const char* {
  if(result_out==0) return nullptr;
#if defined(KYTY_FEX_GUEST)
  const char* error=SemaGuestU64(result_out,&value,true,nullptr,OpWaitWrite);
  if(AdmissionRefusal(error)) error="OUTPUT_CHANGED";
#else
  const char* error=SemaGuestU64(result_out,&value,true);
#endif
  return error && std::string_view(error)=="OUTPUT_MEMORY" ? "OUTPUT_CHANGED" : error;
 };
 const auto copy_back_u32=[&](uint32_t value) -> const char* {
  if(out==0) return nullptr;
#if defined(KYTY_FEX_GUEST)
  const char* error=SemaGuestU32(out,&value,true,nullptr,OpWaitWrite);
  if(AdmissionRefusal(error)) error="OUTPUT_CHANGED";
#else
  const char* error=SemaGuestU32(out,&value,true);
#endif
  // The call's effect is already decided: a copy refused now is a changed output, never an admission refusal.
  return error && std::string_view(error)=="OUTPUT_MEMORY" ? "OUTPUT_CHANGED" : error;
 };
 std::unique_lock lock(f->mutex);
 auto start=std::chrono::steady_clock::now();
 // Same tick rule as the native wait: ceil(timeout / 1 ms) + 1 ticks from the last 1 ms tick, so a zero timeout waits for the next tick.
 const auto tick_ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count())/1000000u;
 auto deadline=std::chrono::steady_clock::time_point(std::chrono::nanoseconds((tick_ns+(uint64_t(timeout)+999u)/1000u+1u)*1000000u));
 std::shared_ptr<EventFlagWaiter> waiter;
#if defined(KYTY_FEX_GUEST)
 if(resumed.active) {
  waiter=resumed.waiter;
  deadline=resumed.deadline;
  start=resumed.start; // the residual counts from the original call, as native
 } else {
#endif
  const auto immediate=[&](const char* kind,int32_t result,uint64_t pattern,bool write_timeout,uint32_t value) -> const char* {
   EventFlagEvent(kind,token,++f->seq,bits,mode,result,f.get(),out!=0 ? int64_t(timeout) : -1,write_timeout ? value : 0);
   lock.unlock();
   if(const char* error=copy_back_u64(pattern)) return error;
   if(write_timeout) { if(const char* error=copy_back_u32(value)) return error; }
   SetSysvResult(&call,result); return nullptr;
  };
  if(f->deleted) return immediate("wait-deleted",kSemaEacces,0,false,0);
  if((f->attr & 0x20u)==0 && f->waiters!=0) return immediate("wait-eperm",kSemaEperm,0,false,0);
  const uint64_t snapshot=f->bits;
  if(EventFlagMet(snapshot,bits,mode)) { f->bits=EventFlagCleared(snapshot,bits,mode); return immediate("wait-now",0,snapshot,true,timeout); }
  // A zero timeout still enqueues, as native does, so a Cancel or Set before the deadline tick can release it.
  waiter=std::make_shared<EventFlagWaiter>();
  waiter->bits=bits; waiter->mode=mode; waiter->priority=priority; waiter->state=0;
  if((f->attr & 0x02u)==0) {
   f->queue.push_back(waiter.get());
  } else {
   auto it=f->queue.begin();
   while(it!=f->queue.end() && (*it)->priority<=waiter->priority) ++it;
   f->queue.insert(it,waiter.get());
  }
  ++f->waiters;
  EventFlagEvent("enqueue",token,++f->seq,bits,mode,0,f.get(),out!=0 ? int64_t(timeout) : -1);
#if defined(KYTY_FEX_GUEST)
 }
#endif
 if(waiter->state==0) {
  lock.unlock();
#if defined(KYTY_FEX_GUEST)
  epoch_guest.Release();
#endif
  SemaPoint(1,token,0); lock.lock();
  while(waiter->state==0) {
   const auto now=std::chrono::steady_clock::now();
   if(EventFlagStopping()) { std::erase(f->queue,waiter.get()); waiter->state=5; break; }
   // Native retires a timed-out waiter from the queue and the waiter count in one critical section.
   if(out!=0 && now>=deadline) { std::erase(f->queue,waiter.get()); waiter->result=f->bits; waiter->state=4; --f->waiters; break; }
   f->cv.wait_for(lock,out!=0 ? std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10),deadline-now) : std::chrono::steady_clock::duration(std::chrono::milliseconds(10)));
#if defined(KYTY_FEX_GUEST)
   if(waiter->state==0 && !EventFlagStopping() && has_identity && GuestExceptionWaitInterruptPending()) {
    // Keep the queued waiter ticket, queue rank, waiter count, and wait-output output protection across the signal handler.
    EventFlagEvent("signal-interrupt",token,++f->seq,bits,mode,0,f.get(),out!=0 ? int64_t(timeout) : -1);
    lock.unlock();
    epoch_guest.Reacquire();
    g_suspended_event_flag_wait={true,cur_rip,cur_rsp,token,bits,result_out,out,retained_guest.on ? call_hle_guest : 0,mode,timeout,f,waiter,deadline,start};
    retained_guest.on=false;
    MarkGuestWaitInterruptedForSignal();
    return nullptr;
   }
#endif
  }
 }
 // The waiter left the queue for good: its state, captured pattern, and residual are final.
 const unsigned state=waiter->state;
 const uint64_t pattern=waiter->result;
 const auto after_wait=std::chrono::steady_clock::now();
 // Native residual: the requested timeout minus the time elapsed since the call, floored at 0.
 const uint64_t elapsed_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(after_wait-start).count());
 const uint32_t residual=state==4 || elapsed_us>=timeout ? 0 : uint32_t(timeout-elapsed_us);
 lock.unlock(); SemaPoint(2,token,0);
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Reacquire(); // effect section of the return: nothing held, then guest output copies (OpWaitWrite, own wait-output exempt)
#endif
 const char* error=state==5 ? "EVENTFLAG_WAIT_ABORTED" : nullptr;
 if(!error) error=copy_back_u64(pattern);
 if(!error) error=copy_back_u32(residual);
 lock.lock();
 const int32_t result=state==1 ? 0 : state==2 ? kSemaEcanceled : state==3 ? kSemaEacces : kSemaEtimedout;
 if(!error) SetSysvResult(&call,result);
 if(state!=4) --f->waiters;
 const char* kind=state==5 ? "abort" : error ? "return-refused" : state==1 ? "wake" : state==2 ? "cancel-wake" : state==3 ? "delete-wake" : "timeout";
 EventFlagEvent(kind,token,++f->seq,bits,mode,state==5 ? 0 : result,f.get(),out!=0 ? int64_t(timeout) : -1,residual);
 if(f->deleted && f->waiters==0) f->cv.notify_all();
 lock.unlock();
 return error;
}
const char* EventFlagCancel(const Import& import,SysvCall& call) {
 if(import.name!="PZku4ZrXJqg[libkernel_v1][libkernel_v1.1][Func]") return "EVENTFLAG_BINDING_REFUSED";
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
 const uint64_t token=call.gp[0],set_pattern=call.gp[1],out=call.gp[2];
 uint32_t number=0;
#if defined(KYTY_FEX_GUEST)
 if(out!=0) { if(const char* error=SemaGuestU32(out,&number,false,nullptr,OpCancelOutput)) return error; }
#else
 if(out!=0) { if(const char* error=SemaGuestU32(out,&number,false)) return error; }
#endif
 const auto f=FindEventFlag(token);
 if(!f) { EventFlagEvent("cancel-early",token,0,set_pattern,0,kSemaEsrch,nullptr); SetSysvResult(&call,kSemaEsrch); return nullptr; }
 if(!EventFlagAttrAdmitted(f->attr)) return "EVENTFLAG_ATTR_UNQUALIFIED";
 int32_t result=0;
 uint32_t cancelled=0;
 {
  std::lock_guard lock(f->mutex);
  if(f->deleted) {
   result=kSemaEsrch;
  } else {
   f->bits=set_pattern;
   // Cancel only still-queued waiters (state==0); released waiters report a zero pattern with ECANCELED.
   for(auto* w:f->queue) {
    if(w->state==0) { w->result=0; w->state=2; ++cancelled; }
   }
   f->queue.clear();
   // Native reports every waiter still inside the call, including ones already woken that have not returned.
   number=f->waiters;
  }
  EventFlagEvent("cancel",token,++f->seq,set_pattern,0,result,f.get(),result==0 ? int64_t(number) : -1);
 }
 if(cancelled!=0) f->cv.notify_all();
 if(result==0 && out!=0) { if(const char* error=SemaGuestU32(out,&number,true,nullptr,
#if defined(KYTY_FEX_GUEST)
  OpCancelOutput
#else
  0
#endif
  )) return std::string_view(error)=="OUTPUT_MEMORY"
#if defined(KYTY_FEX_GUEST)
   || AdmissionRefusal(error)
#endif
   ? "OUTPUT_CHANGED" : error; }
 SetSysvResult(&call,result);
 return nullptr;
}
const char* EventFlagDelete(const Import& import,SysvCall& call) {
 if(import.name!="8mql9OcQnd4[libkernel_v1][libkernel_v1.1][Func]") return "EVENTFLAG_BINDING_REFUSED";
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
 const uint64_t token=call.gp[0];
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch_guest; // released for the drain only (no lock held), taken back at the end of the call
#endif
 std::shared_ptr<KernelEventFlagGuest> f;
 {
  // Removal and the delete witness share the registry lock: no lookup can interleave between them.
  std::lock_guard registry(sema_registry_guest);
  if(const auto it=event_flags.find(token);it!=event_flags.end() && it->second->published) {
   if(!EventFlagAttrAdmitted(it->second->attr)) return "EVENTFLAG_ATTR_UNQUALIFIED";
   f=it->second; event_flags.erase(it);
  }
  if(!f) { EventFlagEvent("delete-early",token,0,0,0,kSemaEsrch,nullptr); SetSysvResult(&call,kSemaEsrch); return nullptr; }
  std::lock_guard lock(f->mutex);
  f->deleted=true;
  for(auto* w:f->queue) {
   if(w->state==0) { w->result=0; w->state=3; }
  }
  f->queue.clear();
  EventFlagEvent("delete",token,++f->seq,0,0,0,f.get());
 }
 f->cv.notify_all();
 SemaPoint(3,token,0);
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Release();
 std::unique_lock lock(f->mutex);
 // Multi-child: the drain bound is a class c diagnostic (MULTI_CHILD_DRAIN_STALL), never a refusal of the call.
 { bool reported=false; while(!f->cv.wait_for(lock,kDiag,[&] { return f->waiters==0; })) if(!reported) { lock.unlock(); StallGuest("DRAIN_STALL","drain",token,0,"eventflag_waiters_inside"); reported=true; lock.lock(); } }
#else
 std::unique_lock lock(f->mutex);
 if(!f->cv.wait_for(lock,std::chrono::seconds(2),[&] { return f->waiters==0; })) return "EVENTFLAG_DELETE_DRAIN_TIMEOUT";
#endif
 EventFlagEvent("delete-done",token,++f->seq,0,0,0,f.get());
 lock.unlock();
#if defined(KYTY_FEX_GUEST)
 epoch_guest.Reacquire();
#endif
 SetSysvResult(&call,int32_t(0));
 return nullptr;
}
enum class EventFlagOp { None, Wait, Set, Clear, Cancel, Delete };
EventFlagOp EventFlagOperation(const std::string& name) {
 if(name=="EventFlag::KernelWaitEventFlag") return EventFlagOp::Wait;
 if(name=="EventFlag::KernelSetEventFlag") return EventFlagOp::Set;
 if(name=="EventFlag::KernelClearEventFlag") return EventFlagOp::Clear;
 if(name=="EventFlag::KernelCancelEventFlag") return EventFlagOp::Cancel;
 if(name=="EventFlag::KernelDeleteEventFlag") return EventFlagOp::Delete;
 return EventFlagOp::None;
}
const char* EventFlagCall(EventFlagOp op,const Import& import,SysvCall& call) {
 switch(op) {
  case EventFlagOp::Wait: return EventFlagWait(import,call);
  case EventFlagOp::Set: return EventFlagUpdate(import,call,false);
  case EventFlagOp::Clear: return EventFlagUpdate(import,call,true);
  case EventFlagOp::Cancel: return EventFlagCancel(import,call);
  case EventFlagOp::Delete: return EventFlagDelete(import,call);
  default: return "EVENTFLAG_BINDING_REFUSED";
 }
}
#endif
