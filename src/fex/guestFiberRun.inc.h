// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
bool FiberCreatePending();
constexpr std::array<unsigned,9> kFiberRegisters={REG_RBX,REG_RBP,REG_RDI,REG_RSI,REG_R12,REG_R13,REG_R14,REG_R15,REG_RSP};
std::array<uint64_t,10> FiberSave(const FEXCore::Core::CPUState& s) {
 std::array<uint64_t,10> words {};
 for(size_t i=0;i<kFiberRegisters.size();++i) words[i]=s.gregs[kFiberRegisters[i]];
 words[9]=s.rip+2;
 return words;
}
void FiberRestore(FEXCore::Core::CPUState& s,const std::array<uint64_t,10>& words,uint32_t result) {
 for(size_t i=0;i<kFiberRegisters.size();++i) s.gregs[kFiberRegisters[i]]=words[i];
 s.rip=words[9]; s.gregs[REG_RAX]=result;
 // Zero guest tags cannot match a live guest RIP. No engine PC survives a transfer or migrates.
 std::memset(g->thread->CallRetStackBase,0,CallRetSize);
 s.callret_sp=reinterpret_cast<uint64_t>(g->thread->CallRetStackBase)+CallRetSize/2;
}
// SysV callee-saved FP control: MXCSR bits 6-15 and the x87 FCW. Status flags stay with the running code.
uint64_t FiberFpSave(const FEXCore::Core::CPUState& s) { return uint64_t(s.mxcsr&0xffc0u)<<16 | s.FCW; }
void FiberFpRestore(FEXCore::Core::CPUState& s,uint64_t fp) {
 // HostFpcrScope rebuilds the guest FPCR rounding mode and FTZ from mxcsr when HandleSyscall returns.
 s.FCW=uint16_t(fp); s.mxcsr=(s.mxcsr&0x3fu)|uint32_t(fp>>16);
}
void FiberInventory(std::vector<InventoryEntry>* inventory) {
 for(const auto& [address,f]:fibers_guest) {
  inventory->push_back({address,sizeof(Libs::Fiber::GuestFiberObject),9,f.owner,f.generation,"fiber_object"});
  inventory->push_back({f.stack,f.size,9,f.runner ? f.runner : f.owner,f.generation,"fiber_stack"});
  if(f.run_output) inventory->push_back({f.run_output,8,9,f.runner,f.generation,"fiber_run_output"});
  if(f.yield_output) inventory->push_back({f.yield_output,8,9,f.owner,f.generation,"fiber_yield_output"});
 }
}
void FiberLifecycleRanges(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t target) {
 const auto found=fibers_guest.find(target);
 if(found!=fibers_guest.end()) {
  const auto& f=found->second;
  std::erase_if(*ranges,[&](const auto& r) { return (r.address==target && std::string_view(r.resource)=="fiber_object") || (r.address==f.stack && std::string_view(r.resource)=="fiber_stack") || (r.address==f.yield_output && std::string_view(r.resource)=="fiber_yield_output"); });
 }
 // The zero-child zero-child shortcut intentionally has no inventory. Add only the new lifetime resources.
 for(const auto& [address,f]:fibers_guest) if(address!=target) {
  const auto add=[&](uint64_t a,uint64_t n,const char* name) { if(a && std::none_of(ranges->begin(),ranges->end(),[&](const auto& r) { return r.address==a && r.size==n; })) ranges->insert(ranges->begin(),{a,n,name}); };
  add(address,sizeof(Libs::Fiber::GuestFiberObject),"fiber_object"); add(f.stack,f.size,"fiber_stack"); add(f.run_output,8,"fiber_run_output"); add(f.yield_output,8,"fiber_yield_output");
 }
}
bool FiberRead(uint64_t address,void* value,uint64_t size) {
 uint64_t host=0; mach_vm_size_t got=0;
 return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(value),&got)==KERN_SUCCESS && got==size;
}
bool FiberWrite(uint64_t address,const void* value,uint32_t size) {
 uint64_t host=0;
 return HlePointer(address,size,true,&host) && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(value),size)==KERN_SUCCESS;
}
bool FiberCode(uint64_t address) {
 const auto* range=FindRange(address);
 return range && range->live && !(address>=g->thunk_page && address<g->thunk_page+ThunkPageSize) && Libs::LibKernel::Memory::CheckFiberEntry(address);
}
std::optional<const char*> FiberRunningFinalize(FEXCore::Core::CPUState& s,Import& import) {
 if(epoch_depth_guest || EpochHeldBySelf() || g->call_depth!=1) return std::nullopt;
 call_hle_guest=g->hle_calls+1;
 RendezvousExclusive rendezvous;
 if(const char* error=rendezvous.Acquire()) return error;
 std::lock_guard registry(child_registry_mutex);
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 const auto found=fibers_guest.find(s.gregs[REG_RDI]);
 if(found==fibers_guest.end() || !found->second.runner) return std::nullopt;
 if(import.name!="JeNX5F-NzQU[Fiber_v1][Fiber_v1.1][Func]" || !HleContractMatches(import.dbg_name,import.signature) || !import.signature || import.signature->adapter!=reinterpret_cast<HleAdapterFn>(import.adapter)) return "BINDING_REFUSED";
 if(g->policy) if(const char* error=g->policy(import.name,import.dbg_name)) return error;
 using Object=Libs::Fiber::GuestFiberObject;
 if(const char* error=Libs::LibKernel::Memory::CheckFiberData(found->first,sizeof(Object),IsGuestCodeOrThunk,nullptr,0)) return error;
 Object object {};
 if(!FiberRead(found->first,&object,sizeof(object)) || object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0) return "FIBER_MAGIC_REFUSED";
 auto* state=Common::GuestMemory::Pointer<uint32_t>(found->first+offsetof(Object,state),4);
 if(std::atomic_ref<uint32_t>(*state).load(std::memory_order_acquire)!=1) return "FIBER_STATE_REFUSED";
 s.gregs[REG_RAX]=0x80590006u; s.rip+=2; ++g->hle_calls; ++g->completed_hle_calls;
 if(import.calls++==0) for(size_t i=0;i<g->imports.size();++i) if(&g->imports[i]==&import) { g->first_calls.push_back(i); break; }
 return static_cast<const char*>(nullptr);
}
void FiberOwnerExit(uint64_t owner) {
 using Object=Libs::Fiber::GuestFiberObject;
 for(auto it=fibers_guest.begin();it!=fibers_guest.end();) {
  if(it->second.owner!=owner) { ++it; continue; }
  const uint64_t zero=0; const uint8_t invalid=0;
  if(it->second.runner || Libs::LibKernel::Memory::CheckFiberData(it->first,sizeof(Object),IsGuestCodeOrThunk,nullptr,0) || !FiberWrite(it->first+offsetof(Object,context),&zero,8) || !FiberWrite(it->first+offsetof(Object,context_valid),&invalid,1)) { Trace("STOP FIBER_OWNER_EXIT_REFUSED guest_resume=0"); _exit(10); }
  auto* state=Common::GuestMemory::Pointer<uint32_t>(it->first+offsetof(Object,state),4);
  uint32_t expected=2;
  if(!std::atomic_ref<uint32_t>(*state).compare_exchange_strong(expected,3,std::memory_order_release,std::memory_order_relaxed)) { Trace("STOP FIBER_OWNER_EXIT_STATE guest_resume=0"); _exit(10); }
  Trace("FIBER_OWNER_EXIT object=%llx generation=%llu continuation_invalidated=1",(unsigned long long)it->first,(unsigned long long)it->second.generation);
  it=fibers_guest.erase(it);
 }
}
const char* FiberTransfer(FEXCore::Core::CPUState& s,Import* import) {
 namespace M=Libs::LibKernel::Memory;
 using Object=Libs::Fiber::GuestFiberObject;
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } errno_restore;
 const bool terminal=import==nullptr,run=import && import->dbg_name=="Fiber::FiberRun",sw=import && import->dbg_name=="Fiber::FiberSwitch",start=run || sw;
 if(epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf() || g->call_depth!=1) return "FIBER_NESTED_REFUSED";
 if(!g->stop_reason.empty()) return g->stop_reason.c_str();
 if(g->exit_requested) return "FIBER_EXIT_REFUSED";
 if(!g->thread || !g->thread->CallRetStackBase || !g->call_ret || g->call_ret==MAP_FAILED) return "FIBER_ENGINE_REFUSED";
 if(import) {
  const auto* expected=run ? "a0LLrZWac0M[Fiber_v1][Fiber_v1.1][Func]" : sw ? "PFT2S-tJ7Uk[Fiber_v1][Fiber_v1.1][Func]" : "B0ZX2hx9DMw[Fiber_v1][Fiber_v1.1][Func]";
  if(import->name!=expected) return "BINDING_REFUSED";
  if(!HleContractMatches(import->dbg_name,import->signature) || import->signature==nullptr || import->signature->adapter!=reinterpret_cast<HleAdapterFn>(import->adapter)) return "SIGNATURE_REFUSED";
  if(!DescribeHle(import->dbg_name,import->signature,import->name).admitted) return "BINDING_REFUSED";
  if(g->policy) if(const char* error=g->policy(import->name,import->dbg_name)) return error;
 }
 uint64_t stack=0,stack_size=0;
 if(!PthreadGuestStack(&stack,&stack_size)) return "THREAD_STACK_REFUSED";
 call_hle_guest=g->hle_calls+1;
 RendezvousExclusive rendezvous;
 if(const char* error=rendezvous.Acquire()) return error;
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 if(FiberCreatePending()) return "CHILD_STATE_REFUSED";
 if(!g->child) { principal_stack_guest=stack; principal_stack_size=stack_size; }
 const uint64_t self=PthreadCurrentToken(),address=start ? s.gregs[REG_RDI] : g->active_fiber_guest;
 const uint64_t input=start ? s.gregs[REG_RSI] : terminal ? 0 : s.gregs[REG_RDI];
 const uint64_t output=start ? s.gregs[REG_RDX] : terminal ? 0 : s.gregs[REG_RSI];
 if(import) {
  uint64_t caller=0; if(!M::DecodeFiberFrame(s.gregs[REG_RSP],&caller)) return "FIBER_FRAME_REFUSED";
  const auto seq=++g->hle_calls;
  if(import->calls++==0) for(size_t i=0;i<g->imports.size();++i) if(&g->imports[i]==import) { g->first_calls.push_back(i); break; }
 }
 const auto result=[&](uint32_t value) { s.gregs[REG_RAX]=value; s.rip+=2; ++g->completed_hle_calls; g_current_import.store(nullptr); return static_cast<const char*>(nullptr); };
 const auto fatal=[](const char* why) -> void { Trace("STOP %s effect=uncertain guest_resume=0",why); std::fflush(nullptr); _exit(10); };
 if(run && Libs::Fiber::HasActiveContext()) return result(0x80590005u);
 if(sw && (!g->active_fiber_guest || !Libs::Fiber::fex_active_context)) return result(0x80590005u);
 if(!start && !address) return terminal ? "TERMINAL_WITHOUT_FIBER" : result(0x80590005u);
 if(address==0 || (address&7)) return start ? result(0x80590004u) : "FIBER_OBJECT_REFUSED";
 const char* branch=nullptr; uint64_t token=0;
 if(const char* error=MembersStable(&branch,&token,true)) return error;
 if(const char* error=MembersEngine()) return error;
 std::vector<InventoryEntry> inventory;
 if(const char* error=Inventory(&inventory)) return error;
 const auto found=fibers_guest.find(address);
 FiberRunGuest* record=found==fibers_guest.end() ? nullptr : &found->second;
 // Switch: the active fiber is suspended like a yield, the target is entered like a run.
 const auto current_found=sw ? fibers_guest.find(g->active_fiber_guest) : fibers_guest.end();
 FiberRunGuest* current=current_found==fibers_guest.end() ? nullptr : &current_found->second;
 if(sw && (!current || current->runner!=self || current->suspended)) return "FIBER_OWNER_REFUSED";
 const auto own=[&](const InventoryEntry& e) { return record && e.cls==9 && e.call==record->generation; };
 std::vector<M::FiberProtectedRange> resources;
 for(const auto& e:inventory) if(!own(e)) resources.push_back({e.address,e.size,e.resource});
 if(const char* error=M::CheckFiberData(address,sizeof(Object),IsGuestCodeOrThunk,resources.data(),resources.size())) return error;
 Object object {};
 if(!FiberRead(address,&object,sizeof(object))) return "FIBER_READ_REFUSED";
 if(object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0) return start ? result(0x80590004u) : "FIBER_MAGIC_REFUSED";
 auto* state=Common::GuestMemory::Pointer<uint32_t>(address+offsetof(Object,state),4);
 if(std::atomic_ref<uint32_t>(*state).load(std::memory_order_acquire)!=(start ? 2u : 1u)) return start ? result(0x80590006u) : "FIBER_STATE_REFUSED";
 if(record && (record->stack!=object.addr_context || record->size!=object.size_context || record->entry!=object.entry || record->initial!=object.arg_on_initialize)) return "FIBER_GENERATION_REFUSED";
 if(!start && (!record || record->runner!=self || !Libs::Fiber::fex_active_context)) return "FIBER_OWNER_REFUSED";
 if(object.addr_context==0 || (object.addr_context&15) || object.size_context<512 || (object.size_context&15) || object.size_context>64*1024*1024 || !Common::GuestMemory::Valid(object.addr_context,object.size_context) || object.context_start!=object.addr_context || object.context_end!=object.addr_context+object.size_context) return "FIBER_STACK_REFUSED";
 if(!FiberCode(object.entry)) return "FIBER_ENTRY_REFUSED";
 if(const char* error=M::CheckFiberData(object.addr_context,object.size_context,IsGuestCodeOrThunk,resources.data(),resources.size())) return error;
 const M::FiberProtectedRange control{address,sizeof(Object),"fiber_object"};
 if(const char* error=M::CheckFiberRanges(object.addr_context,object.size_context,&control,1)) return error;
 uint64_t marker=0;
 if(!FiberRead(object.addr_context,&marker,8) || marker!=0x7149f2ca7149f2caull) return "FIBER_CANARY_REFUSED";
 const auto valid_context=[&](const std::array<uint64_t,10>& words,bool fiber,const FiberRunGuest* on=nullptr) {
  const uint64_t begin=on ? on->stack : fiber ? object.addr_context : stack,n=on ? on->size : fiber ? object.size_context : stack_size;
  uint64_t caller=0;
  return n>=16 && words[8]>=begin+8 && words[8]-begin<=n-8 && (words[8]&7)==0 && words[9]>=g->thunk_page+ThunkSlot && words[9]<g->thunk_page+(g->imports.size()+1)*ThunkSlot && (words[9]-g->thunk_page)%ThunkSlot==ThunkSyscall+2 && M::DecodeFiberFrame(words[8],&caller) && ((!fiber && caller==g->done) || (FindRange(caller) && FindRange(caller)->live && !(caller>=g->thunk_page && caller<g->thunk_page+ThunkPageSize)));
 };
 const auto continuation=terminal ? std::array<uint64_t,10>{} : FiberSave(s);
 const uint64_t fp=FiberFpSave(s);
 if(!terminal && !valid_context(continuation,!run,current)) return "FIBER_CONTINUATION_REFUSED";
 const bool resume=record && record->suspended;
 uint64_t return_cell=0;
 if(start && resume && (!FiberRead(record->saved[8],&return_cell,8) || return_cell!=record->saved_return)) return "FIBER_RETURN_CELL_CHANGED";
 if(!run && (!FiberRead(g->fiber_thread_context[8],&return_cell,8) || return_cell!=(sw ? current : record)->thread_return)) return "THREAD_RETURN_CELL_CHANGED";
 if(terminal && s.gregs[REG_RSP]!=(object.context_end&~uint64_t(15))) return "FIBER_TERMINAL_STACK_REFUSED";
 if(start && (object.context_valid!=uint8_t(resume) || (resume && (object.context!=address+offsetof(Object,saved_context) || !std::equal(record->saved.begin(),record->saved.end(),object.saved_context) || !valid_context(record->saved,true))))) return "FIBER_SAVED_REFUSED";
 if(!run && !valid_context(g->fiber_thread_context,false)) return "THREAD_CONTINUATION_REFUSED";
 Object current_object {};
 if(sw) if(const char* error=M::CheckFiberData(g->active_fiber_guest,sizeof(Object),IsGuestCodeOrThunk,nullptr,0)) return error;
 if(sw && (!FiberRead(g->active_fiber_guest,&current_object,sizeof(current_object)) || current_object.state!=1 || current_object.magic_start!=0xdef1649c || current_object.magic_end!=0xb37592a0 || current_object.addr_context!=current->stack || current_object.size_context!=current->size)) return "FIBER_GENERATION_REFUSED";
 // Outputs may be legitimate stack buffers. Only the actual object/control aliases and other owners are excluded.
 const auto check_output=[&](uint64_t p,bool thread_output) -> const char* {
  if(!p) return nullptr;
  if(p&7) return "FIBER_OUTPUT_ALIGNMENT";
  std::vector<M::FiberProtectedRange> excluded{control,{object.addr_context,8,"fiber_low_canary"},{(object.context_end&~uint64_t(15))-8,8,"fiber_terminal_cell"}};
  excluded.push_back({run ? continuation[8] : g->fiber_thread_context[8],8,"thread_return_cell"});
  if(!run && !terminal) excluded.push_back({continuation[8],8,"fiber_return_cell"});
  if(resume) excluded.push_back({record->saved[8],8,"fiber_return_cell"});
  if(sw) { excluded.push_back({g->active_fiber_guest,sizeof(Object),"fiber_object"}); excluded.push_back({current->stack,8,"fiber_low_canary"}); excluded.push_back({((current->stack+current->size)&~uint64_t(15))-8,8,"fiber_terminal_cell"}); }
  for(const auto& e:inventory) {
   if(own(e)) continue;
   // A Switch output is normally a local of the suspending fiber.
   if(sw && !thread_output && e.cls==9 && e.call==current->generation && std::string_view(e.resource)=="fiber_stack") continue;
   if(thread_output && stack_size>=8 && p>=stack && p-stack<=stack_size-8 && e.owner==self && (e.cls==1 || (e.cls==4 && (std::string_view(e.resource)=="stack" || std::string_view(e.resource)=="stack_mapping")))) continue;
   excluded.push_back({e.address,e.size,e.resource});
  }
  return M::CheckFiberData(p,8,IsGuestCodeOrThunk,excluded.data(),excluded.size());
 };
 if(const char* error=check_output(output,run)) return error;
 if(start && resume) if(const char* error=check_output(record->yield_output,false)) return error;
 if(!start) if(const char* error=check_output(record->run_output,true)) return error;
 const bool fresh=start && !record;
 if(fresh) {
  if(fibers_guest.size()>=4096 || fiber_generation==UINT64_MAX) return "FIBER_CAPACITY_REFUSED";
  auto [it,inserted]=fibers_guest.emplace(address,FiberRunGuest{});
  record=&it->second; record->stack=object.addr_context; record->size=object.size_context; record->entry=object.entry; record->initial=object.arg_on_initialize; record->generation=++fiber_generation; record->owner=self;
 }
 if(start) {
  uint32_t expected=2;
  if(!std::atomic_ref<uint32_t>(*state).compare_exchange_strong(expected,1,std::memory_order_acq_rel,std::memory_order_acquire)) { if(fresh) fibers_guest.erase(address); return result(0x80590006u); }
  const uint64_t run_output=sw ? current->run_output : output;
  const auto run_args=sw ? current->run_args : std::array<uint64_t,6>{address,input,output,0,0,0};
  if(run) {
   g->fiber_thread_context=continuation; g->fiber_thread_fp=fp;
   if(!FiberRead(continuation[8],&record->thread_return,8)) fatal("THREAD_RETURN_READ");
  } else {
   const uint64_t from=g->active_fiber_guest; const uint8_t valid=1; const uint64_t saved=from+offsetof(Object,saved_context);
   record->thread_return=current->thread_return;
   if(!FiberWrite(from+offsetof(Object,context),&saved,8) || !FiberWrite(saved,continuation.data(),sizeof(current_object.saved_context)) || !FiberWrite(from+offsetof(Object,context_valid),&valid,1)) fatal("FIBER_SUSPEND_COPY");
   if(!FiberRead(continuation[8],&current->saved_return,8)) fatal("FIBER_RETURN_READ");
   current->saved=continuation; current->saved_fp=fp; current->suspended=true; current->yield_output=output; current->run_output=0; current->runner=0;
  }
  const auto target=resume ? record->saved : std::array<uint64_t,10>{0,0,object.arg_on_initialize,input,0,0,0,0,(object.context_end&~uint64_t(15))-8,object.entry};
  if(resume && record->yield_output && !FiberWrite(record->yield_output,&input,8)) fatal("FIBER_RESUME_COPY");
  if(!resume) { const uint64_t terminal_pc=g->done+10; if(!FiberWrite(target[8],&terminal_pc,8)) fatal("FIBER_START_COPY"); }
  const uint64_t zero=0;
  if(!FiberWrite(address+offsetof(Object,arg_on_run),&input,8) || !FiberWrite(address+offsetof(Object,arg_on_return),&zero,8)) fatal("FIBER_ARGUMENT_COPY");
  record->run_args=run_args;
  record->runner=self; record->owner=self; record->run_output=run_output; record->yield_output=0; record->suspended=false;
  const uint64_t from=g->active_fiber_guest;
  g->active_fiber_guest=address; Libs::Fiber::fex_active_context=true;
  FiberRestore(s,target,0);
  // A fresh fiber starts with its caller's FP control; a resumed one gets back its own.
  if(resume) FiberFpRestore(s,record->saved_fp);
  // The suspended caller becomes IDLE only after the target frame is installed.
  if(sw) { auto* from_state=Common::GuestMemory::Pointer<uint32_t>(from+offsetof(Object,state),4); uint32_t running=1; if(!std::atomic_ref<uint32_t>(*from_state).compare_exchange_strong(running,2u,std::memory_order_release,std::memory_order_relaxed)) fatal("FIBER_PUBLICATION"); }
 } else {
  const uint64_t returned=terminal ? 0 : input;
  const auto run_args=record->run_args;
  if(record->run_output && !FiberWrite(record->run_output,&returned,8)) fatal("FIBER_RETURN_COPY");
  object.arg_on_return=returned; object.context_valid=!terminal; object.context=terminal ? 0 : address+offsetof(Object,saved_context);
  if(!terminal) std::copy(continuation.begin(),continuation.end(),object.saved_context);
  if(!FiberWrite(address+offsetof(Object,context),&object.context,8) || !FiberWrite(address+offsetof(Object,saved_context),object.saved_context,sizeof(object.saved_context)) || !FiberWrite(address+offsetof(Object,arg_on_return),&returned,8) || !FiberWrite(address+offsetof(Object,context_valid),&object.context_valid,1)) fatal("FIBER_SUSPEND_COPY");
  if(!terminal && !FiberRead(continuation[8],&record->saved_return,8)) fatal("FIBER_RETURN_READ");
  record->saved=continuation; record->saved_fp=fp; record->suspended=!terminal; record->yield_output=output; record->run_output=0; record->runner=0;
  FiberRestore(s,g->fiber_thread_context,terminal ? 0x80590006u : 0u);
  FiberFpRestore(s,g->fiber_thread_fp);
  g->active_fiber_guest=0; Libs::Fiber::fex_active_context=false;
  if(terminal) fibers_guest.erase(address);
  // All values and the destination frame are installed before another Run/Finalize may acquire IDLE.
  uint32_t expected=1;
  if(!std::atomic_ref<uint32_t>(*state).compare_exchange_strong(expected,terminal ? 3u : 2u,std::memory_order_release,std::memory_order_relaxed)) fatal("FIBER_PUBLICATION");
  if(g->result_policy) { const uint64_t args[6]={run_args[0],run_args[1],run_args[2],run_args[3],run_args[4],run_args[5]}; const auto reason=g->result_policy("Fiber::FiberRun",args,terminal ? 0x80590006u : 0u); if(!reason.empty()) { g->stop_reason=reason; return g->stop_reason.c_str(); } }
 }
 if(import) ++g->completed_hle_calls;
 g_current_import.store(nullptr);
 return nullptr;
}
#endif
