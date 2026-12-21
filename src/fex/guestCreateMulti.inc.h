// SPDX-License-Identifier: GPL-2.0-only
// Creation with one member or more. The principal holds E exclusively from L0 (before its first check)
// to L3 (start gate): no HLE, exit section or join effect of another thread can run in between, so the member set M and
// the VM generation are stable by construction and only asserted. Phases: P0 preflight (capacity, member state,
// inventory O1/O2 with historical codes first, creation-cell), P1 reservation, P2 candidate initialisation (no other lock; the
// candidate never takes E), P3 revalidation, P4 publication, P5 start gate. Rollbacks are triggered by facts only; a
// stall is named (class c) and never decides.
#if defined(KYTY_FEX_GUEST)
const char* CreateMulti(SysvCall& call,uint64_t rsp,bool posix) {
 namespace M=Libs::LibKernel::Memory;
 const uint64_t self=PthreadCurrentToken(),tx_hle=call_hle_guest;
 // A caller already holding E (exit section, or a view inside a dispatch) would wait on itself: named refusal before E.
 if(EpochHeldBySelf()) { Trace("REFUSAL_CAUSE call=%llx:%llu branch=nested_epoch create=1 child=%d",(unsigned long long)self,(unsigned long long)tx_hle,g->child); return "NESTED_EPOCH_REFUSED"; }
 // Child caller: the principal's side comes from principal_guest (read under E, which excludes its HLE writers);
 // g is the caller's own State, proven equal to the principal's engine tables by MembersEngine.
 if(g->child && (principal_guest==nullptr || principal_guest==g)) return "CHILD_STATE_REFUSED";
 State& principal=g->child ? *principal_guest : *g;
 const bool active=Libs::Fiber::HasActiveContext() || g->active_fiber_guest;
 if(active && (g->child || g!=principal_guest || self!=first_principal_token || !Libs::Fiber::fex_active_context || !g->active_fiber_guest || g->call_depth!=1 || epoch_depth_guest || epoch_released_guest || !g->thread || !g->ctx)) return "ACTIVE_FIBER_REFUSED";
 std::optional<EpochExclusive> epoch;
 std::optional<RendezvousExclusive> rendezvous;
 // An exception must not release parked guests after an uncertain reservation or publication.
 struct ActiveException { bool active; int depth=std::uncaught_exceptions(); ~ActiveException() { if(active && std::uncaught_exceptions()>depth) { Trace("STOP ACTIVE_CREATE_EXCEPTION guest_resume=0"); _exit(10); } } } exception{active};
 if(active) { rendezvous.emplace(); if(const char* error=rendezvous->Acquire()) return error; }
 else epoch.emplace(0);
 const uint64_t gen=creation_generation+1;
 { std::lock_guard lock(epoch_holders); epoch_writer_gen=gen; }
 if(posix && call.gp[0]==0) { call.rax=Libs::Posix::POSIX_EINVAL; return nullptr; }
 // P0, capacity before any retained snapshot, registration, context or publication.
 {
  std::lock_guard registry(child_registry_mutex);
  if(pending_child) { Trace("ASSERT pending_create tx=%llx:%llu",(unsigned long long)self,(unsigned long long)tx_hle); _exit(10); }
  if(live_children.load()>=kChildPlaces) { Trace("REFUSAL_CAUSE call=%llx:%llu tx=%llx:%llu:%llu branch=capacity places=%llu K=%llu",(unsigned long long)self,(unsigned long long)tx_hle,(unsigned long long)self,(unsigned long long)tx_hle,(unsigned long long)gen,(unsigned long long)live_children.load(),(unsigned long long)kChildPlaces); return "CAPACITY_REFUSED"; }
 }
 uint64_t main_stack=0,main_size=0;
 if(!PthreadGuestStack(&main_stack,&main_size) || (!active && (rsp<main_stack || rsp-main_stack>=main_size))) return "MAIN_STACK_UNPROVEN";
 const uint64_t output=call.gp[0],attr_cell=call.gp[1],entry=call.gp[2],arg=call.gp[3],name=posix ? 0 : call.gp[4];
 uint64_t active_generation=0,active_return=0;
 Libs::Fiber::GuestFiberObject active_object {};
 std::array<M::FiberProtectedRange,4> active_controls {};
 uint64_t output_host=0;
 if(output==0 || output%8!=0 || !HlePointer(output,8,true,&output_host)) return "OUTPUT_REFUSED";
 CreateAttrSnapshot snapshot;
 if((!posix && attr_cell==0) || !PthreadSnapshotGuestAttr(attr_cell,&snapshot.attr,HlePointer)) return "ATTR_REFUSED";
 snapshot.live=true;
#if defined(KYTY_FEX_TEST_HOOKS)
 ++create_snapshots;
#endif
 int detached=-1; void* stack_address=nullptr; size_t stack_size=0;
 if(Libs::LibKernel::PthreadAttrGetdetachstate(&snapshot.attr,&detached)!=0) return "ATTR_REFUSED";
 if(Libs::LibKernel::PthreadAttrGetstack(&snapshot.attr,&stack_address,&stack_size)!=0) return "ATTR_REFUSED";
 auto stack=reinterpret_cast<uint64_t>(stack_address);
 if(stack_size<0x4000 || stack_size>64*1024*1024) return "STACK_REFUSED";
 // Automatic stack (no Setstack): like libkernel, a fresh guest Stack range with a NONE guard below it. It then
 // passes every check of a supplied stack; it is unmapped here on any refusal before the place is counted, by FreeChild after.
 struct AutoStack { uint64_t mapping=0,size=0; ~AutoStack() { if(mapping!=0 && M::KernelMunmap(mapping,size)!=0) { Trace("EXIT76 site=auto_stack_unmap"); _exit(76); } } } auto_stack;
 if(stack_address==nullptr) {
  // x86 adds 1 MiB to every automatic stack, then rounds it; the attribute keeps the requested guard.
  stack_size=(stack_size+0x100000+0x3fff)&~size_t(0x3fff);
  size_t guard=0;
  if(Libs::LibKernel::PthreadAttrGetguardsize(&snapshot.attr,&guard)!=0 || guard>0x100000) return "STACK_REFUSED";
  // Without a guard two adjacent Stack ranges would merge and report both stacks as one.
  if(guard==0) return "STACK_GUARD_REFUSED";
  guard=(guard+0x3fff)&~size_t(0x3fff);
  const uint64_t size=stack_size+guard;
  const uint64_t mapped=M::AllocateGuestStackMemory(0,size,Common::VirtualMemory::Mode::ReadWrite,"stack");
  if(mapped==0) {
   const int error=Libs::LibKernel::KERNEL_ERROR_EAGAIN;
   call.rax=static_cast<uint64_t>(static_cast<int64_t>(posix ? PosixCreateError(error) : error));
   return nullptr;
  }
  auto_stack.mapping=mapped; auto_stack.size=size;
  if(guard!=0 && M::KernelMprotect(reinterpret_cast<void*>(mapped),guard,0)!=0) return "STACK_REFUSED";
  stack=auto_stack.mapping+guard;
  if(Libs::LibKernel::PthreadAttrSetstack(&snapshot.attr,reinterpret_cast<void*>(stack),stack_size)!=0) return "STACK_REFUSED";
 } else if(Libs::LibKernel::PthreadAttrSetguardsize(&snapshot.attr,0)!=0) return "STACK_REFUSED"; // A supplied stack has no guard.
 if(stack==0 || stack>=Common::GuestMemory::Domain || stack_size>Common::GuestMemory::Domain-stack) return "STACK_REFUSED";
 std::unique_lock registry(child_registry_mutex);
 // main_stack is the caller's own stack; main-stack stays the principal's (recorded by the principal itself).
 if(active && (main_stack!=principal_stack_guest || main_size!=principal_stack_size || !Common::GuestMemory::Valid(main_stack,main_size))) return "MAIN_STACK_UNPROVEN";
 if(!g->child && !active) {
  principal_stack_guest=main_stack; principal_stack_size=main_size;
 }
 const char* branch=nullptr; uint64_t member=0;
 if(const char* error=MembersStable(&branch,&member)) { MemberRefusal(branch,member); return error; }
 if(g->child) {
  const auto found=children.find(self);
  if(found==children.end() || found->second->state.get()!=g || !found->second->usable_guest || found->second->retired_guest) { MemberRefusal("caller",self); return "MEMBER_STATE_REFUSED"; }
 }
 if(MembersEngine()) return "CHILD_STATE_REFUSED";
 // Historical classes (principal side and the first two members) keep their single-child codes; the rest is the multi-child inventory.
 std::vector<M::FiberProtectedRange> historical;
 HistoricalCreateRanges(&historical,attr_cell,false);
 auto side=historical.size();
 historical.push_back({main_stack,main_size,"main_stack"});
 std::optional<M::FiberMemoryGuard> memory; memory.emplace();
 struct GuardedSnapshotReset { CreateAttrSnapshot& snapshot; ~GuardedSnapshotReset() { snapshot.Reset(); } } guarded_snapshot{snapshot};
 if(active) {
  using Object=Libs::Fiber::GuestFiberObject;
  const auto current=fibers_guest.find(g->active_fiber_guest);
  if(current==fibers_guest.end() || current->second.owner!=self || current->second.runner!=self) return "FIBER_OWNER_REFUSED";
  const auto& f=current->second;
  std::vector<InventoryEntry> inventory;
  if(const char* error=Inventory(&inventory)) return error;
  std::vector<M::FiberProtectedRange> resources;
  for(const auto& e:inventory) resources.push_back({e.address,e.size,e.resource});
  if(const char* error=M::CheckFiberRanges(0,0,resources.data(),resources.size())) return error;
  if(std::erase_if(resources,[&](const auto& r) { return r.address==current->first && r.size==sizeof(Object) && std::string_view(r.resource)=="fiber_object"; })!=1) return "INVENTORY_UNPROVEN";
  if(const char* error=M::CheckFiberData(current->first,sizeof(Object),IsGuestCodeOrThunk,resources.data(),resources.size())) return error;
  Object object {};
  if(!FiberRead(current->first,&object,sizeof(object)) || !f.generation || f.suspended || object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0 || object.state!=1 || object.addr_context!=f.stack || object.size_context!=f.size || object.entry!=f.entry || object.arg_on_initialize!=f.initial || (f.stack&15) || f.size<512 || (f.size&15) || f.size>64*1024*1024 || !Common::GuestMemory::Valid(f.stack,f.size) || object.context_start!=f.stack || object.context_end!=f.stack+f.size) return "FIBER_GENERATION_REFUSED";
  if(!FiberCode(f.entry) || rsp<f.stack+8 || rsp-f.stack>f.size-8 || (rsp&7)) return "STACK_ARGUMENTS_REFUSED";
  resources.push_back({current->first,sizeof(Object),"fiber_object"});
  if(std::erase_if(resources,[&](const auto& r) { return r.address==f.stack && r.size==f.size && std::string_view(r.resource)=="fiber_stack"; })!=1) return "INVENTORY_UNPROVEN";
  if(const char* error=M::CheckFiberData(f.stack,f.size,IsGuestCodeOrThunk,resources.data(),resources.size())) return error;
  uint64_t marker=0,caller=0,thread_return=0,terminal=0;
  if(!FiberRead(f.stack,&marker,8) || marker!=0x7149f2ca7149f2caull || !FiberRead(f.stack+f.size-8,&terminal,8) || terminal!=g->done+10) return "FIBER_CANARY_REFUSED";
  const auto frame_code=[&](uint64_t address) { const auto* code=FindRange(address); uint64_t host=0; return code && code->live && !(address>=g->thunk_page && address-g->thunk_page<ThunkPageSize) && HlePointer(address,1,false,&host); };
  const auto& thread=g->fiber_thread_context;
  if(main_size<16 || thread[8]<main_stack+8 || thread[8]-main_stack>main_size-8 || (thread[8]&7) || thread[9]<g->thunk_page+ThunkSlot || thread[9]>=g->thunk_page+(g->imports.size()+1)*ThunkSlot || (thread[9]-g->thunk_page)%ThunkSlot!=ThunkSyscall+2 || !FiberRead(thread[8],&thread_return,8) || thread_return!=f.thread_return || !M::DecodeFiberFrame(thread[8],&caller) || (caller!=g->done && !frame_code(caller))) return "THREAD_CONTINUATION_REFUSED";
  // OpCreateOutput exempts only the current virtual stack, never its canaries or either return cell.
  active_controls={{{f.stack,8,"fiber_low_canary"},{(f.stack+f.size)-8,8,"fiber_terminal_cell"},{rsp,8,"fiber_return_cell"},{thread[8],8,"thread_return_cell"}}};
  if(const char* error=M::CheckFiberRanges(rsp,8,active_controls.data(),2)) return error;
  if(!M::DecodeFiberFrame(rsp,&caller) || !frame_code(caller)) return "FIBER_FRAME_REFUSED";
  if(std::erase_if(resources,[&](const auto& r) { return r.address==main_stack && r.size==main_size && std::string_view(r.resource)=="main_stack"; })!=1) return "INVENTORY_UNPROVEN";
  if(const char* error=M::CheckFiberRanges(thread[8],8,resources.data(),resources.size())) return error;
  active_generation=f.generation; active_return=caller; std::memcpy(&active_object,&object,sizeof(object));
  historical.insert(historical.begin()+side,active_controls.begin(),active_controls.end()); side+=active_controls.size();
 }
 M::CreateRefusal detail; uint64_t previous=0;
 const auto refused=[&](const char* reason) {
  Trace("REFUSAL_DETAIL reason=%s output=%llx previous=%llx previous_measured=1 alias=%llx mapping_type=%d inventory=%d stack=%llx size=%llx",reason,(unsigned long long)output,(unsigned long long)previous,(unsigned long long)detail.alias,detail.mapping_type,detail.inventory,(unsigned long long)stack,(unsigned long long)stack_size);
  return reason;
 };
 if(!HlePointer(output,8,true,&output_host)) return "OUTPUT_REFUSED";
 mach_vm_size_t got=0;
 if(GuestMachRead(output_host,8,reinterpret_cast<mach_vm_address_t>(&previous),&got)!=KERN_SUCCESS || got!=8) return "OUTPUT_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=M::CheckCreateOutput(output,historical.data(),side,&detail)) return refused(error);
 // The output is a write cell, not the owner of a child's life. A previous value
 // naming a registered child is overwritten by a successful commit only; that child keeps its token, registry entry and
 // place until its join (no implicit detach, cleanup, recycling or capacity change). Without child-caller the single-child rule stays.
#if defined(KYTY_FEX_GUEST)
 const bool previous_live=children.contains(previous);
#else
 if(children.contains(previous)) return refused("OUTPUT_REFUSED");
#endif
 {
  const std::vector<M::FiberProtectedRange> side_ranges(historical.begin(),historical.begin()+side);
  if(const char* error=InventoryOutput(OpCreateOutput,output,8,side_ranges,&hit)) { if(hit) InventoryRefusal(OpCreateOutput,output,8,*hit); return error; }
 }
 detail={};
 if(const char* error=M::CheckCreateStack(stack,stack_size,IsGuestCodeOrThunk,historical.data(),historical.size(),&detail)) return refused(error);
 if(const char* error=InventoryOutput(OpCreateStack,stack,stack_size,historical,&hit)) { if(hit) InventoryRefusal(OpCreateStack,stack,stack_size,*hit); return error; }
 uint64_t stack_host=0;
 if(!HlePointer(stack,stack_size,true,&stack_host)) return refused("STACK_REFUSED");
 const auto* range=FindRange(entry); uint64_t entry_host=0;
 if(range==nullptr || !range->live || (entry>=g->thunk_page && entry-g->thunk_page<ThunkPageSize) || !HlePointer(entry,1,false,&entry_host) || (!g->options.tso && !g->options.allow_no_tso)) return "ENTRY_REFUSED";
 const auto read_byte=[](uint64_t address,char* out) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,1,false,&host) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==1; };
 uint32_t length=0; uint64_t fingerprint=0;
 if(const char* error=M::CopyCreateName(name,read_byte,&length,&fingerprint)) return error;
 const auto stack_digest=M::CatalogueDigest(stack,stack_size),output_digest=M::CatalogueDigest(output,8);
#if defined(KYTY_FEX_TEST_HOOKS)
 // Inherited closed-preflight mode of the historical suites: every check above ran, nothing is reserved or created.
 if(preflight_only) return "SECOND_CONTEXT_CREATION_CLOSED";
#endif
 // creation-cell: the guest cells of this transaction, until L3 or the end of the rollback.
 create_cells_guest.push_back({output,8,self,tx_hle,"create_output"});
 if(attr_cell!=0) create_cells_guest.push_back({attr_cell,8,self,tx_hle,"attr_cell"});
 const auto drop_cells=[&] { std::erase_if(create_cells_guest,[&](const auto& c) { return c.tid==self && c.hle==tx_hle; }); };
 std::vector<std::pair<uint64_t,std::shared_ptr<Child>>> members(children.begin(),children.end());
 std::sort(members.begin(),members.end(),[](const auto& a,const auto& b) { return a.first<b.first; });
 const uint64_t usable_before=usable_contexts.load(),places_before=live_children.load();
 // P1 reservation (defensive assertions: E excludes any other creation or VM operation).
 auto child=std::make_shared<Child>();
 child->second_guest=true; child->entry=entry; child->arg=arg; child->attr=snapshot.attr; child->stack=stack; child->stack_size=stack_size;
 child->owns_stack=child->flexible_stack=auto_stack.mapping!=0; child->mapping=auto_stack.mapping; child->mapping_size=auto_stack.size;
#if defined(KYTY_FEX_TEST_HOOKS)
 child->fault_guest=second_fault;
#endif
 if(pending_child || !M::BeginCreateVm()) { Trace("ASSERT create_vm_reservation tx=%llx:%llu",(unsigned long long)self,(unsigned long long)tx_hle); _exit(10); }
 child->creation_generation=++creation_generation;
 child->state=std::make_unique<State>(); auto& state=*child->state;
 // Thread destructors are process-wide (KernelSetThreadDtors writes the caller's State under E shared): the principal's.
 state.options=g->options; state.thread_dtors=principal.thread_dtors; state.child=true; state.thunk_page=g->thunk_page; state.done=g->done; state.error_trap=g->error_trap;
 state.imports=g->imports; state.import_index=g->import_index; state.ranges=g->ranges; state.policy=g->policy; state.result_policy=g->result_policy;
 state.creation_generation=child->creation_generation;
 for(auto& i:state.imports) i.calls=0;
 for(auto& r:state.ranges) { r.translations=0; r.first_block=0; }
 snapshot.attr=nullptr; snapshot.live=false;
#if defined(KYTY_FEX_TEST_HOOKS)
 --create_snapshots;
#endif
 pending_child=child; pending_child_set.store(bool(pending_child),std::memory_order_release);
 const auto vm_before=M::VmGeneration();
 memory.reset(); registry.unlock();
 EpochPoint(3,self,gen);
 bool counted=false,native=false;
 const auto rollback=[&](const char* reason,int native_error=0) -> const char* {
  M::EndCreateVm();
  if(native) {
   { std::lock_guard lock(child->mutex); child->abandon=true; child->start=true; child->cv.notify_all(); }
   EpochPoint(7,self,gen);
   { std::unique_lock lock(child->mutex); bool reported=false;
     while(!child->cv.wait_for(lock,kDiag,[&] { return child->finished; })) if(!reported) { lock.unlock(); StallGuest("ROLLBACK_STALL","rollback",child->token,gen,"candidate_finished"); reported=true; lock.lock(); } }
   if(pthread_join(child->native,nullptr)!=0) { Trace("ROLLBACK_JOIN_FAILED reason=%s",reason); _exit(10); }
   ++joined_children;
  }
  if(counted) FreeChild(*child); else if(child->attr) Libs::LibKernel::PthreadAttrDestroy(&child->attr);
  { std::lock_guard lock(child_registry_mutex); pending_child.reset(); pending_child_set.store(bool(pending_child),std::memory_order_release); pending_cv.notify_all(); drop_cells(); }
  uint64_t checked_host=0,checked_value=0; bool preserved=false;
  { M::FiberMemoryGuard check_memory; if(HlePointer(output,8,true,&checked_host)) { std::memcpy(&checked_value,reinterpret_cast<const void*>(checked_host),8); preserved=checked_value==previous; } }
  Trace("ROLLBACK reason=%s creation=%llu output_preserved=%d child_contexts=%llu children=%llu pending=0",reason,(unsigned long long)child->creation_generation,preserved,(unsigned long long)live_contexts.load(),(unsigned long long)live_children.load());
  Trace("ROLLBACK_CLEAN tx=%llx:%llu:%llu places=%llu places_before=%llu usable=%llu usable_before=%llu r8=0",(unsigned long long)self,(unsigned long long)tx_hle,(unsigned long long)gen,(unsigned long long)live_children.load(),(unsigned long long)places_before,(unsigned long long)usable_contexts.load(),(unsigned long long)usable_before);
  if(!preserved) return "OUTPUT_INTEGRITY_FAILED";
  if(posix && native_error!=0) { call.rax=PosixCreateError(native_error); return nullptr; }
  return reason;
 };
#if defined(KYTY_FEX_TEST_HOOKS)
 if(second_hook) second_hook(1);
#endif
 if(child->fault_guest==1) return rollback("TOKEN_REFUSED");
 child->token=PthreadRegisterGuestThread(child->attr); ++live_children; counted=true;
 if(child->owns_stack) { auto_stack.mapping=0; ++live_stacks; }
 pthread_sigmask(SIG_SETMASK,nullptr,&child->caller_mask);
 if(child->fault_guest==2) return rollback("NATIVE_REFUSED");
 if(const int result=CreateJitThread(&child->native,GuestChildMain,child.get()); result!=0) return rollback("NATIVE_REFUSED",result);
 native=true; ++created_children;
 // The candidate's lateness is diagnosed, never decided on: MULTI_CHILD_READY_STALL replaces the historical timeout rollback.
 { std::unique_lock lock(child->mutex); bool reported=false;
   while(!child->cv.wait_for(lock,kDiag,[&] { return child->ready; })) if(!reported) { lock.unlock(); StallGuest("READY_STALL","P2",child->token,gen,"candidate_ready"); reported=true; lock.lock(); } }
 if(!child->initialized) return rollback(child->fault_guest==3 ? "TLS_REFUSED" : "CONTEXT_REFUSED");
#if defined(KYTY_FEX_TEST_HOOKS)
 if(second_hook) second_hook(2);
#endif
#if defined(KYTY_FEX_GUEST)
 // The exclusive epoch keeps the previous child's mirror registered through commit.
 const bool previous_identity=previous_live && PthreadGuestThreadKnown(previous);
#endif
 // P3 revalidation: M unchanged (asserted), place and usable invariants, distinct contexts, O1/O2, generation.
 registry.lock(); memory.emplace();
 const auto cancel=[&](const char* reason) { memory.reset(); registry.unlock(); return rollback(reason); };
 if(pending_child!=child) return cancel("REVALIDATION_REFUSED");
 if(active) {
  const auto current=fibers_guest.find(g->active_fiber_guest);
  Libs::Fiber::GuestFiberObject object {}; uint64_t caller=0,thread_return=0,marker=0,terminal=0;
  if(current==fibers_guest.end() || current->second.generation!=active_generation || current->second.owner!=self || current->second.runner!=self || current->second.suspended || !FiberRead(current->first,&object,sizeof(object)) || std::memcmp(&object,&active_object,sizeof(object))!=0 || !M::DecodeFiberFrame(rsp,&caller) || caller!=active_return || !FiberRead(g->fiber_thread_context[8],&thread_return,8) || thread_return!=current->second.thread_return || !FiberRead(active_object.addr_context,&marker,8) || marker!=0x7149f2ca7149f2caull || !FiberRead(active_object.context_end-8,&terminal,8) || terminal!=g->done+10) return cancel("REVALIDATION_REFUSED");
  if(state.active_fiber_guest || state.fiber_thread_context!=std::array<uint64_t,10>{} || child->fs_guest==g->thread->CurrentFrame->State.fs_cached || child->gs_guest==g->thread->CurrentFrame->State.gs_cached) return cancel("TLS_REFUSED");
 }
 if(children.size()!=members.size() || !std::all_of(members.begin(),members.end(),[](const auto& m) { const auto found=children.find(m.first); return found!=children.end() && found->second==m.second; })) { Trace("ASSERT member_set tx=%llx:%llu",(unsigned long long)self,(unsigned long long)tx_hle); _exit(10); }
 if(MembersStable(&branch,&member)) { MemberRefusal(branch,member); return cancel("REVALIDATION_REFUSED"); }
 if(live_children.load()!=members.size()+1 || usable_contexts.load()!=usable_before || live_contexts.load()<usable_before+1) return cancel("REVALIDATION_REFUSED");
 const auto candidate_context=reinterpret_cast<uint64_t>(state.ctx.get());
 if(state.thunk_page!=g->thunk_page || state.ranges.size()!=g->ranges.size() || state.imports.size()!=g->imports.size() || state.thread==nullptr || candidate_context==0 || state.ctx.get()==g->ctx.get() || state.ctx.get()==principal.ctx.get()) return cancel("CONTEXT_REFUSED");
 for(const auto& [id,m]:members) if(!m->retired_guest && reinterpret_cast<uint64_t>(MemberContext(*m))==candidate_context) return cancel("CONTEXT_REFUSED");
 std::vector<M::FiberProtectedRange> revalidated;
 HistoricalCreateRanges(&revalidated,attr_cell,true);
 if(active) revalidated.insert(revalidated.end(),active_controls.begin(),active_controls.end());
 uint64_t host=0,current=0;
 if(!HlePointer(output,8,true,&host) || M::CheckCreateOutput(output,revalidated.data(),revalidated.size(),&detail)) return cancel("OUTPUT_REVALIDATION_REFUSED");
 if(InventoryOutput(OpCreateOutput,output,8,revalidated,&hit)) { if(hit) InventoryRefusal(OpCreateOutput,output,8,*hit); return cancel("OUTPUT_REVALIDATION_REFUSED"); }
#if defined(KYTY_FEX_GUEST)
 if(detail.direct_output && !M::CpuDestination(output,host,8)) return cancel("OUTPUT_REVALIDATION_REFUSED");
#endif
 std::memcpy(&current,reinterpret_cast<void*>(host),8);
 if(current!=previous || M::CatalogueDigest(output,8)!=output_digest || M::CatalogueDigest(stack,stack_size)!=stack_digest) return cancel("GENERATION_REFUSED");
 std::erase_if(revalidated,[&](const auto& r) { return r.resource==std::string_view("stack") && (r.address==stack || (child->owns_stack && r.address==child->mapping && r.size==child->mapping_size)); });
 revalidated.push_back({main_stack,main_size,"main_stack"});
 if(M::CheckCreateStack(stack,stack_size,IsGuestCodeOrThunk,revalidated.data(),revalidated.size(),&detail)) return cancel("RESOURCE_REVALIDATION_REFUSED");
 if(InventoryOutput(OpCreateStack,stack,stack_size,revalidated,&hit)) { if(hit) InventoryRefusal(OpCreateStack,stack,stack_size,*hit); return cancel("RESOURCE_REVALIDATION_REFUSED"); }
 uint64_t added=0,generation=0;
 if(child->fault_guest==7 || !M::CheckCreateVm(IsGuestCodeOrThunk,&added,&generation)) return cancel("GENERATION_REFUSED");
 if(child->fs_guest==0 || child->gs_guest!=child->fs_guest || state.tls_ranges.empty() || std::none_of(state.tls_ranges.begin(),state.tls_ranges.end(),[&](const auto& r) { return child->fs_guest>=r.address && child->fs_guest-r.address<r.size; })) return cancel("TLS_REFUSED");
 if(child->fault_guest==6) return cancel("PUBLICATION_REFUSED");
 // Last cancellable step: a detached attribute detaches the ready native thread before it can start; the rollback joins it otherwise.
 if(detached!=0) { if(pthread_detach(child->native)!=0) return cancel("NATIVE_REFUSED"); child->detached_guest=true; }
 // P4 publication (L2): generation to the principal, every usable member and the candidate; no FEX pointer of a retired
 // member is read (its witness carries no context).
 if(!g->child) first_principal_token=self;
 // A child caller is a usable member: the loop below publishes its generation too.
 principal.vm_generation_guest=generation; state.vm_generation_guest=generation;
 for(const auto& [id,m]:members) {
  if(m->retired_guest) { continue; }
  m->state->vm_generation_guest=generation;
 }
 children.emplace(child->token,child); child->usable_guest=true; ++usable_contexts;
 std::memcpy(reinterpret_cast<void*>(host),&child->token,8); std::memcpy(&current,reinterpret_cast<void*>(host),8);
 if(current!=child->token) { Trace("PUBLICATION_INTEGRITY_FAILED"); _exit(10); }
#if defined(KYTY_FEX_GUEST)
 // Bound to this COMMIT (same tx triple), after its publication integrity check; never emitted by a rollback.
#endif
 M::EndCreateVm();
 // P5 start gate (L3): the commit witness precedes the release; creation-cell leaves, then E is released by the scope.
 { std::lock_guard lock(child->mutex); child->start=true; child->cv.notify_all(); }
 pending_child.reset(); pending_child_set.store(bool(pending_child),std::memory_order_release); pending_cv.notify_all(); drop_cells();
 memory.reset(); registry.unlock(); call.rax=0;
 return nullptr;
}
#endif
