// SPDX-License-Identifier: GPL-2.0-only
// Included in the FEX runtime; guest handles never contain a native address.
#if defined(KYTY_FEX_GUEST)
std::atomic<uint64_t> kernel_sema_next{0x4a52700000000001ull};
// event_flag (process-registry builds only): KernelCreateEventFlag(out, name, attr, pattern64, param) through the same admission,
// name copy and output commit; its record goes to the event flag registry, never to the semaphore one.
// Refusal site and range cause of the last Create on this thread, printed by the STOP trace (several sites share a code).
thread_local const char* kernel_sema_site="-";
thread_local Libs::LibKernel::Memory::FiberRangesCause kernel_sema_cause{};
const char* KernelCreateSemaCall(const Import& import,Loader::SysvCall& call,uint64_t rsp,bool event_flag=false) {
 namespace M=Libs::LibKernel::Memory;
 kernel_sema_site="-"; kernel_sema_cause={};
 if(event_flag) { if(import.name!="BpFoboUJoZU[libkernel_v1][libkernel_v1.1][Func]") return "EVENTFLAG_BINDING_REFUSED"; }
 else if(import.name!="188x57JYp0g[libkernel_v1][libkernel_v1.1][Func]") return "BINDING_REFUSED";
#if !defined(KYTY_FEX_GUEST)
 // Per-State registry (no process-registry process registry): a Create stays principal-only.
 if(g->child) { kernel_sema_site="child_caller"; return "CHILD_STATE_REFUSED"; }
#endif
 const bool active_fiber=Libs::Fiber::HasActiveContext();
 if(active_fiber) {
#if defined(KYTY_FEX_GUEST)
  if(event_flag || g!=principal_guest || g->call_depth!=1 || !Libs::Fiber::fex_active_context || !g->active_fiber_guest) return "ACTIVE_FIBER_REFUSED";
#else
  return "ACTIVE_FIBER_REFUSED";
#endif
 }
 const auto attr=uint32_t(call.gp[2]); const auto init=int32_t(call.gp[3]),maximum=int32_t(call.gp[4]);
 if(event_flag) {
  // Native eventFlag.cpp EINVAL, before any guest access: NULL output or name, non-NULL param, attr bits outside 0x33,
  // queue nibble 3, thread nibble 0x30. Every other attr (0x00..0x22) and any 64-bit pattern are accepted as native.
  if(call.gp[0]==0 || call.gp[1]==0 || call.gp[4]!=0 || (attr & ~0x33u)!=0 || (attr & 0x0fu)==3 || (attr & 0xf0u)==0x30) { SetSysvResult(&call,int32_t(0x80020016u)); return nullptr; }
 } else {
  if(call.gp[0]==0) return "OUTPUT_NULL";
  if(call.gp[1]==0 || attr>2 || init<0 || maximum<=0 || init>maximum) { SetSysvResult(&call,int32_t(0x80020016u)); return nullptr; }
 }
 uint64_t main_stack=0,main_stack_size=0;
 const bool stack_known=PthreadGuestStack(&main_stack,&main_stack_size);
 std::vector<M::FiberProtectedRange> ranges; uint64_t child_token=0;
 bool child_own_local=false;
#if defined(KYTY_FEX_GUEST)
 // Up to two live children, running or not; their resources are excluded, the kernel-sema validation is unchanged.
 // The inventory is taken inside the memory transaction that also covers validation and commit (recursive guard).
 if(!g->options.tso && !g->options.allow_no_tso) return "TSO_REQUIRED";
 std::unique_lock child_lock(child_registry_mutex);
 M::FiberMemoryGuard inventory_lock;
 size_t live=0;
 // On a child the pthread stack lookup returns the caller's own stack: only the principal records the principal stack.
 if(stack_known && !g->child) { principal_stack_guest=main_stack; principal_stack_size=main_stack_size; }
 if(const char* error=AdmitSemaChildren(&ranges,&child_token,&live)) return error;
#if defined(KYTY_FEX_GUEST)
 if(active_fiber) {
  const auto fiber=fibers_guest.find(g->active_fiber_guest);
  const auto self=PthreadCurrentToken();
  if(fiber==fibers_guest.end() || fiber->second.owner!=self || fiber->second.runner!=self) return "ACTIVE_FIBER_REFUSED";
  const auto& entry=fiber->second;
  if(!Common::GuestMemory::Valid(entry.stack,entry.size) || rsp<entry.stack || rsp-entry.stack>=entry.size) return "ACTIVE_FIBER_REFUSED";
  // Keep the fiber stack and its physical aliases excluded from the output and name.
  ranges.push_back({entry.stack,entry.size,"caller_fiber_stack"});
 }
#endif
 if(g->child) {
  // Child caller (semaphore or event flag, process-registry process registries): its rsp must lie in its own stack, and the principal's stack, TLS and errno/localtime
  // pages join the exclusions of the children (caller included). Relabelled so that CreateKernelSema never applies
  // the own-stack exemptions (last range "main_stack") to the principal's stack for a child. Codes distinct from the older refusal.
  if(!stack_known || rsp<main_stack || rsp-main_stack>=main_stack_size) return "CHILD_STACK_REFUSED";
  std::vector<M::FiberProtectedRange> principal;
  if(!SemaPrincipalRanges(principal_stack_guest,principal_stack_size,&principal) || M::CheckFiberRanges(0,0,principal.data(),principal.size())) return "OUTPUT_CONTEXT_REFUSED";
  for(auto& r:principal) if(std::string_view(r.resource)=="main_stack") r.resource="principal_stack";
  ranges.insert(ranges.end(),principal.begin(),principal.end());
  // A live local above the return address in the caller's own stack, proven by its pthread range equal to its registry
  // record: that stack (not its TLS/errno) leaves the exclusions and becomes the last "main_stack" range, so the commit
  // and OpSemaOutput apply the principal's own_local rules to it. The caller is blocked in this HLE; no other thread owns its stack.
  if(main_stack_size>=8 && call.gp[0]>=rsp+8 && call.gp[0]-main_stack<=main_stack_size-8 && SemaOwnStack(main_stack,main_stack_size,&ranges)) {
   ranges.push_back({main_stack,main_stack_size,"main_stack"});
   child_own_local=true;
  }
  // Any other output touching the caller's own stack stays refused here, whatever the inventory exempts by token.
  if(!child_own_local && call.gp[0]<main_stack+main_stack_size && main_stack<call.gp[0]+8) { kernel_sema_site="own_stack_unproven"; return "CHILD_RANGE_REFUSED"; }
 }
#else
 std::unique_lock child_lock(child_registry_mutex,std::try_to_lock);
 if(!child_lock.owns_lock()) return "CHILD_NOT_QUIESCENT";
 if(const char* error=AdmitFiberChild(&ranges,&child_token)) return std::string_view(error)=="CHILD_NOT_QUIESCENT" ? "CHILD_NOT_QUIESCENT" : "CHILD_STATE_REFUSED";
#endif
 if((child_token!=0 || active_fiber) && !g->child) {
  if(!stack_known || (!active_fiber && (rsp<main_stack || rsp-main_stack>=main_stack_size))) { kernel_sema_site="principal_stack"; return "CHILD_STATE_REFUSED"; }
  ranges.push_back({main_stack,main_stack_size,"main_stack"});
 }
 // A live local above the return address: OpSemaOutput must still scan every other resource, the own stack being its only exemption.
 const bool own_local=child_own_local || (!active_fiber && !g->child && child_token!=0 && call.gp[0]>=rsp+8 && main_stack_size>=8 && call.gp[0]-main_stack<=main_stack_size-8);
 // Success traces: output in the caller's pthread stack (principal or child), else elsewhere.
 M::FiberMemoryGuard memory_lock;
 if(M::CheckFiberRanges(0,0,ranges.data(),ranges.size(),&kernel_sema_cause)) { kernel_sema_site="exclusions"; return "CHILD_STATE_REFUSED"; }
#if defined(KYTY_FEX_GUEST)
 // OpSemaOutput: a target that no historical exclusion covers is checked against the whole inventory (own stack exempt).
 { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpSemaOutput,call.gp[0],8,own_local ? std::vector<M::FiberProtectedRange>(ranges.begin(),ranges.end()-1) : ranges,&hit)) { if(hit) InventoryRefusal(OpSemaOutput,call.gp[0],8,*hit); return error; } }
#endif
#if !defined(KYTY_FEX_GUEST)
 if(g->kernel_sema_count==g->kernel_semas.size()) return "REGISTRY_EXHAUSTED";
#endif
 auto token=kernel_sema_next.load();
 do { if(token==UINT64_MAX) return "REGISTRY_EXHAUSTED"; } while(!kernel_sema_next.compare_exchange_weak(token,token+1));
#if defined(KYTY_FEX_GUEST)
 // The process registry replaces the per-State table: slot reserved before the output commit, published only after it.
 if(const char* error=event_flag ? InsertEventFlag(token,attr,call.gp[3]) : InsertSema(token,attr,init,maximum)) return error;
#endif
 M::KernelSemaObject object {}; object.token=token;
 // Native eventFlag.cpp refuses a name with no NUL in its first 32 bytes, before touching the output.
 if(event_flag) object.name_limit=32;
 int32_t result=0;
 // Name excludes child resources, while the destination also excludes the main stack snapshot.
 kernel_sema_site="commit";
 if(const char* error=M::CreateKernelSema(call.gp,rsp,&object,IsGuestCodeOrThunk,&result,ranges.data(),ranges.size())) {
#if defined(KYTY_FEX_GUEST)
  if(event_flag) RemoveEventFlag(token); else RemoveSema(token);
#endif
  // Poison before either exclusion is released: the child must never resume a partial commit.
  if(std::string_view(error)=="ROLLBACK_FAILED") { fiber_poisoned.store(true); Trace("STOP ROLLBACK_FAILED mutated=unknown native_entered=0"); Trace("POISONED_EXIT child_resume=0 principal_resume=0 exclusion_held=1"); _exit(10); }
  return error;
 }
 SetSysvResult(&call,result);
#if defined(KYTY_FEX_GUEST)
 if(result!=0) { if(event_flag) RemoveEventFlag(token); else RemoveSema(token); return nullptr; }
 if(event_flag) {
  PublishEventFlag(token,object.name);
  return nullptr;
 }
 PublishSema(token,object.name);
#else
 g->kernel_semas[g->kernel_sema_count++]=object;
#endif
 return nullptr;
}
#endif
