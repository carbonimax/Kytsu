// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
std::atomic<uint64_t> jit_invalidations{0}; // FEX invalidation calls (witness: stays 0 with two members or more)
#endif
#if defined(KYTY_FEX_GUEST)
using InvalidationMutex=std::remove_reference_t<decltype(std::declval<FEXCore::Context::Context&>().GetCodeInvalidationMutex())>;
struct InvalidationGuest {
 std::array<State*,2> states {};
 std::vector<std::unique_lock<InvalidationMutex>> locks;
 explicit InvalidationGuest(State* child):states{g,child} {
  for(auto* state:states) {
   if(!state || !state->ctx || !state->thread) return;
  }
  if(states[0]->ctx.get()==states[1]->ctx.get()) return;
  // Single principal owns registry+memory. Child is parked and cannot compile, dispatch or destroy.
  for(auto* state:states) locks.emplace_back(state->ctx->GetCodeInvalidationMutex());
 }
 bool valid() const { return locks.size()==2; }
 const char* Apply(uint64_t address,uint64_t size) {
  if(!valid()) return "JIT_INVALIDATION_UNPROVEN";
  for(auto* state:states) {
#if defined(KYTY_FEX_TEST_HOOKS)
   ++jit_invalidations;
#endif
   state->ctx->InvalidateCodeBuffersCodeRange(address,size);
   state->ctx->InvalidateThreadCachedCodeRange(state->thread,address,size);
  }
  return nullptr;
 }
};
thread_local InvalidationGuest* active_invalidation=nullptr;
const char* InvalidateMprotect(uint64_t address,uint64_t size) {
 if(!active_invalidation) return "JIT_INVALIDATION_UNPROVEN";
 if(const char* error=active_invalidation->Apply(address,size)) return error;
 return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
// With two members or more no invalidation is ever constructed; MprotectFex still requires a callback.
const char* NoInvalidation(uint64_t,uint64_t) { return nullptr; }
bool ChildGuardCaller(uint64_t stack,uint64_t size);
// Multi-member VM admission under E (dispatch), registry and memory guard:
// closed code domain first, then member state and engine tables, then the inventory with no exemption (O3/O4).
const char* MultiAdmission(unsigned op,uint64_t address,uint64_t size,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges) {
 const auto call=[] { return std::make_pair((unsigned long long)PthreadCurrentToken(),(unsigned long long)g->hle_calls); };
 const char* branch=nullptr; uint64_t member=0;
 if(ActiveCodeGuest(address,size,&branch)) { Trace("REFUSAL_CAUSE call=%llx:%llu branch=active_code_%s op=O%u target=%llx size=%llx",call().first,call().second,branch,op,(unsigned long long)address,(unsigned long long)size); return "ACTIVE_CODE_REFUSED"; }
 if(const char* error=MembersStable(&branch,&member)) { MemberRefusal(branch,member); return error; }
 if(const char* error=MembersEngine()) return error;
 static thread_local std::vector<InventoryEntry> inventory; inventory.clear();
 if(const char* error=Inventory(&inventory)) { Trace("REFUSAL_CAUSE call=%llx:%llu branch=inventory_unproven_%s op=O%u target=%llx size=%llx",call().first,call().second,unproven_branch,op,(unsigned long long)address,(unsigned long long)size); return error; }
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(op,address,size,{},&hit)) { if(hit) InventoryRefusal(op,address,size,*hit); return error; }
 for(const auto& e:inventory) ranges->push_back({e.address,e.size,e.cls==1 ? "main_stack" : e.cls==4 ? "stack" : "tls"});
 return nullptr;
}
const char* MprotectMulti(Loader::SysvCall& call,uint64_t rsp,bool stack_known,uint64_t main_stack,uint64_t main_size,const char* stack_why,std::unique_lock<RegistryMutex>& registry) {
 namespace M=Libs::LibKernel::Memory;
 bool active=false;
#if defined(KYTY_FEX_GUEST)
 active=Libs::Fiber::fex_active_context;
#endif
 if(!stack_known || (!active && (rsp<main_stack || rsp-main_stack>=main_size))) {
  return "CHILD_STATE_REFUSED";
 }
 std::optional<M::FiberMemoryGuard> memory_lock(std::in_place);
 std::vector<M::FiberProtectedRange> ranges;
#if defined(KYTY_FEX_GUEST)
 if(active && !fibers_guest.contains(g->active_fiber_guest)) return "FIBER_OWNER_REFUSED";
#endif
 if(const char* error=MultiAdmission(OpGuard,call.gp[0],call.gp[1],&ranges)) return error;
#if defined(KYTY_FEX_GUEST)
 if(active) {
  using Object=Libs::Fiber::GuestFiberObject;
  const uint64_t self=PthreadCurrentToken();
  const auto current=fibers_guest.find(g->active_fiber_guest);
  if(g!=principal_guest || self!=first_principal_token || main_stack!=principal_stack_guest || main_size!=principal_stack_size || !Common::GuestMemory::Valid(main_stack,main_size)) return "CHILD_STATE_REFUSED";
  if(current==fibers_guest.end() || current->second.owner!=self || current->second.runner!=self) return "FIBER_OWNER_REFUSED";
  const auto& f=current->second;
  if(const char* error=M::CheckFiberData(current->first,sizeof(Object),IsGuestCodeOrThunk,nullptr,0)) return error;
  const auto read=[](uint64_t address,void* value,uint64_t size) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(value),&got)==KERN_SUCCESS && got==size; };
  Object object {};
  if(!read(current->first,&object,sizeof(object)) || !f.generation || f.suspended || object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0 || object.state!=1 || object.addr_context!=f.stack || object.size_context!=f.size || object.entry!=f.entry || object.arg_on_initialize!=f.initial || (f.stack&15) || f.size<512 || (f.size&15) || f.size>64*1024*1024 || !Common::GuestMemory::Valid(f.stack,f.size) || object.context_start!=f.stack || object.context_end!=f.stack+f.size) return "FIBER_GENERATION_REFUSED";
  if(rsp<f.stack+8 || rsp-f.stack>f.size-8 || (rsp&7)) return "STACK_ARGUMENTS_REFUSED";
  if(const char* error=M::CheckFiberRanges(0,0,ranges.data(),ranges.size())) return error;
  auto frame_ranges=ranges;
  if(std::erase_if(frame_ranges,[&](const auto& r) { return r.address==f.stack && r.size==f.size; })!=1) return "CHILD_STATE_REFUSED";
  if(const char* error=M::CheckFiberData(f.stack,f.size,IsGuestCodeOrThunk,frame_ranges.data(),frame_ranges.size())) return error;
  uint64_t marker=0,caller=0;
  if(!read(f.stack,&marker,8) || marker!=0x7149f2ca7149f2caull) return "FIBER_CANARY_REFUSED";
  frame_ranges.push_back({f.stack,8,"fiber_low_canary"});
  frame_ranges.push_back({((f.stack+f.size)&~uint64_t(15))-8,8,"fiber_terminal_cell"});
  if(const char* error=M::CheckFiberRanges(rsp,8,frame_ranges.data(),frame_ranges.size())) return error;
  const auto* code=M::DecodeFiberFrame(rsp,&caller) ? FindRange(caller) : nullptr; uint64_t host=0;
  if(!code || !code->live || (caller>=g->thunk_page && caller<g->thunk_page+ThunkPageSize) || !HlePointer(caller,1,false,&host)) return "FIBER_FRAME_REFUSED";
 }
#endif
 const M::DirectGuardOwner guard=g->child && g->rendezvous_guest ?
     M::DirectGuardOwner{PthreadCurrentToken(),g->rendezvous_guest->incarnation} : M::DirectGuardOwner{};
#if defined(KYTY_FEX_GUEST)
 if(g->child && int32_t(call.gp[2])==0xf2) {
  const auto address=call.gp[0];
  if(!guard || (address&0x3fff) || call.gp[1]!=0x4000 || !Common::GuestMemory::Valid(address,0x4000))
   return "GUARD_RESTORE_ARGUMENTS";
  const char* error=nullptr;
  if(M::DirectGuardNeedsCp()) {
   memory_lock.reset();
   registry.unlock();
   EpochBlockGuest epoch;
   epoch.Release();
   if(!epoch.Released()) return "GUARD_RESTORE_EPOCH";
   const auto deadline=std::chrono::steady_clock::now()+kDiag;
   do {
    if(std::chrono::steady_clock::now()>=deadline) return "GUARD_RESTORE_TIMEOUT";
    error=M::DirectGuardEffect(address,deadline,[address,guard,deadline]() -> const char* {
     const AuthorityStopWorld stop_world; // guard restore: keeps the rendezvous under thread model bit 8 (runs on the CP)
     GpuCodeAuthority authority;
     const auto status=authority.TryAcquire(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)));
     if(status==M::DirectCpuStatus::RetryAuthority) return "GUARD_RETRY_AUTHORITY";
     const M::DirectCpuAlias page{address,0x4000};
     if(status!=M::DirectCpuStatus::Ready || !authority.Allows(std::span(&page,1))) return "GUARD_RESTORE_AUTHORITY";
     if(std::chrono::steady_clock::now()>=deadline) return "GUARD_RESTORE_TIMEOUT";
     std::vector<InventoryEntry> inventory;
     if(const auto* error=Inventory(&inventory)) return error;
     std::vector<M::FiberProtectedRange> stacks;
     for(const auto& e:inventory) {
      if(e.cls==1) stacks.push_back({e.address,e.size,"main_stack"});
      if(e.cls==4) stacks.push_back({e.address,e.size,"stack"});
     }
     return M::RestoreDirectGuard(address,guard,stacks,deadline);
    });
    if(error && std::string_view(error)=="GUARD_RETRY_AUTHORITY") std::this_thread::yield();
    else break;
   } while(true);
   epoch.Reacquire();
  } else {
   error=M::RestoreDirectGuard(address,guard,ranges);
  }
  if(error) return error;
  SetSysvResult(&call,int(0));
  return nullptr;
 }
#endif
 if(call.gp[0]==0 || call.gp[0]>=Common::GuestMemory::Domain || (call.gp[0]&0x3fff)!=0 || (call.gp[1]&0x3fff)!=0 || call.gp[1]>Common::GuestMemory::Domain-call.gp[0] || (uint32_t(call.gp[2])&~0x37u)!=0) { SetSysvResult(&call,int32_t(0x80020016)); return nullptr; }
 // Whole 16 KiB pages, CPU rights only (NONE/R/W/RW); EXEC and GPU bits stay refused by MprotectFex.
 if((uint32_t(call.gp[2])&~3u)!=0) return "SHAPE_REFUSED";
 int result=0; M::FiberRangesCause cause;
 if(const char* error=M::MprotectFex(call.gp[0],call.gp[1],int32_t(call.gp[2]),IsGuestCodeOrThunk,&result,ranges.data(),ranges.size(),true,true,NoInvalidation,&cause,guard)) {
  if(std::string_view(error)=="ROLLBACK_FAILED") { fiber_poisoned.store(true); Trace("STOP ROLLBACK_FAILED mutated=unknown native_entered=0"); Trace("POISONED_EXIT child_resume=0 principal_resume=0 exclusion_held=1"); _exit(10); }
  return error;
 }
 SetSysvResult(&call,result);
 uint64_t usable=0; const auto members=Members(&usable);
 return nullptr;
}
#endif
const char* MprotectCall(const Import& import,Loader::SysvCall& call,uint64_t rsp,[[maybe_unused]] uint64_t caller=0) {
 namespace M=Libs::LibKernel::Memory;
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 if(import.name!="vSMAm3cxYTY[libkernel_v1][libkernel_v1.1][Func]") return "BINDING_REFUSED";
 if(g->child) {
#if defined(KYTY_FEX_GUEST)
  const auto prot=int32_t(call.gp[2]);
  if(call.gp[1]!=0x4000 || (prot!=0
#if defined(KYTY_FEX_GUEST)
      && prot!=0xf2
#endif
      ) || g->call_depth!=1 || g->active_fiber_guest || Libs::Fiber::HasActiveContext() ||
     epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest || !EpochHeldBySelf()) return "CHILD_STATE_REFUSED";
#else
  return "CHILD_STATE_REFUSED";
#endif
 }
 // Host pages are 16 KiB: a range that does not cover whole host pages cannot be protected exactly. EINVAL, as
 // before, with no effect: never widen rights on a shared host page, never report an unapplied restriction as done.
 if(call.gp[1]!=0 && ((call.gp[0]|call.gp[1])&0x3fff) && int32_t(call.gp[2])!=0x11 && int32_t(call.gp[2])!=0x12) {
  SetSysvResult(&call,int32_t(0x80020016)); return nullptr;
 }
#if defined(KYTY_FEX_GUEST)
 if(const uint64_t heap=HeapTraceGuestPage()) {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  const M::FiberProtectedRange mirror{heap,0x4000,"main_heap_trace"};
  if(const char* error=M::CheckFiberRanges(call.gp[0],call.gp[1],&mirror,1)) return error;
 }
#endif
 if(call.gp[1]!=0 && (int32_t(call.gp[2])==0x11 || int32_t(call.gp[2])==0x12)) {
#if defined(KYTY_FEX_GUEST)
  const uint64_t address=call.gp[0],size=call.gp[1];
  if(!address || address>=Common::GuestMemory::Domain || (address & 0x3fff) || !size || size>Common::GuestMemory::Domain-address || size>UINT64_MAX-0x3fff) { SetSysvResult(&call,int32_t(0x80020016)); return nullptr; }
  const uint64_t rounded=(size+0x3fff)&~uint64_t(0x3fff);
  if(rounded>Common::GuestMemory::Domain-address) { SetSysvResult(&call,int32_t(0x80020016)); return nullptr; }
  int result=int32_t(0x80020016);
  const char* error=InitMemoryEffect(address,rounded,true,0,false,[&] { return M::MprotectElf(address,rounded,int32_t(call.gp[2]),InitCode,&result,nullptr,0); });
  if(error && std::string_view(error)=="ROLLBACK_FAILED") { fiber_poisoned.store(true); Trace("POISONED_EXIT child_resume=0 principal_resume=0 exclusion_held=1"); std::fflush(nullptr); _exit(10); }
  if(error) return error;
  SetSysvResult(&call,result);
  return nullptr;
#else
  return "ELF_PREREQUISITES_DISABLED";
#endif
 }
#if defined(KYTY_FEX_GUEST)
 if(Libs::Fiber::HasActiveContext() || g->active_fiber_guest) {
  if(!Libs::Fiber::fex_active_context || !g->active_fiber_guest || g->call_depth!=1 || epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest || !EpochHeldBySelf()) return "ACTIVE_FIBER_REFUSED";
 }
#else
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
#endif
#if defined(KYTY_FEX_GUEST)
 {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  std::vector<M::FiberProtectedRange> mirrors;
  if(principal_guest) for(const uint64_t page:{principal_guest->agc_defaults_mapping.load(),principal_guest->agc_internal_defaults_mapping.load()}) if(page) mirrors.push_back({page,0x4000,"agc_defaults_owned"});
  if(const auto error=M::CheckFiberRanges(call.gp[0],call.gp[1],mirrors.data(),mirrors.size())) return error;
 }
#endif
 uint64_t main_stack=0,main_stack_size=0; const char* stack_why=nullptr;
 const bool stack_known=PthreadGuestStack(&main_stack,&main_stack_size,&stack_why);
#if defined(KYTY_FEX_GUEST)
 // A child guard uses the full inventory, including the caller's own stack and retained objects.
 { std::unique_lock registry(child_registry_mutex); const auto decision_children=live_children.load();
 if(g->child && (!stack_known || !ChildGuardCaller(main_stack,main_stack_size))) return "CHILD_STATE_REFUSED";
 if(g->child || decision_children>=2
#if defined(KYTY_FEX_GUEST)
 || !fibers_guest.empty() || g->active_fiber_guest
#endif
) {
 return MprotectMulti(call,rsp,stack_known,main_stack,main_stack_size,stack_why,registry); } }
#endif
 std::unique_lock child_lock(child_registry_mutex,std::try_to_lock);
 if(!child_lock.owns_lock()) return "CHILD_NOT_QUIESCENT";
 std::vector<M::FiberProtectedRange> ranges; uint64_t token=0;
#if defined(KYTY_FEX_TEST_HOOKS)
 mprotect_admission=true;
 const char* admission=AdmitMprotectChild(&ranges,&token);
 mprotect_admission=false;
 if(const char* error=admission) return std::string_view(error)=="CHILD_NOT_QUIESCENT" ? "CHILD_NOT_QUIESCENT" : "CHILD_STATE_REFUSED";
#else
 if(const char* error=AdmitMprotectChild(&ranges,&token)) return std::string_view(error)=="CHILD_NOT_QUIESCENT" ? "CHILD_NOT_QUIESCENT" : "CHILD_STATE_REFUSED";
#endif
 if(!stack_known || rsp<main_stack || rsp-main_stack>=main_stack_size) return "CHILD_STATE_REFUSED";
 ranges.push_back({main_stack,main_stack_size,"main_stack"});
 if(token!=0) {
#if defined(KYTY_FEX_GUEST)
  if(g->errno_mapping!=0) ranges.push_back({g->errno_mapping,0x4000,"main_errno"});
  if(g->boot_env_mapping!=0) ranges.push_back({g->boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
  if(g->localtime_mapping!=0) ranges.push_back({g->localtime_mapping,0x4000,"main_localtime"});
#endif
 }
 if(const char* error=CheckMprotectState(token)) return error;
 M::FiberMemoryGuard memory_lock;
 bool inventoried=false;
 const char* (*invalidate)(uint64_t,uint64_t)=nullptr;
#if defined(KYTY_FEX_GUEST)
 std::unique_ptr<InvalidationGuest> invalidation;
 struct ResetInvalidation { ~ResetInvalidation() { active_invalidation=nullptr; } } reset;
 if(token!=0) {
  if(call.gp[0]==0 || call.gp[0]>=Common::GuestMemory::Domain || (call.gp[0]&0x3fff)!=0 || (call.gp[1]&0x3fff)!=0 || call.gp[1]>Common::GuestMemory::Domain-call.gp[0] || (uint32_t(call.gp[2])&~0x37u)!=0) { SetSysvResult(&call,int32_t(0x80020016)); return nullptr; }
  if((uint32_t(call.gp[2])&~3u)!=0) return "SHAPE_REFUSED";
  invalidation=std::make_unique<InvalidationGuest>(MprotectChildState(token));
  if(!invalidation->valid()) return "JIT_INVALIDATION_UNPROVEN";
  active_invalidation=invalidation.get(); inventoried=true; invalidate=InvalidateMprotect;
 }
#endif
 int result=0;
 if(const char* error=M::MprotectFex(call.gp[0],call.gp[1],int32_t(call.gp[2]),IsGuestCodeOrThunk,&result,ranges.data(),ranges.size(),token!=0,inventoried,invalidate)) {
  if(std::string_view(error)=="ROLLBACK_FAILED") {
   fiber_poisoned.store(true);
   Trace("STOP ROLLBACK_FAILED mutated=unknown native_entered=0");
   Trace("POISONED_EXIT child_resume=0 principal_resume=0 exclusion_held=1");
   _exit(10);
  }
  return error;
 }
 SetSysvResult(&call,result);
 return nullptr;
}
#endif
