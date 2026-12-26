// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
// Ordinary naming (anything but the 16 KiB guard) under the caller's admission and memory guard: refuse a span touching
// a protected resource, then rename as the single-thread path does. Lock order: registry, guard, operation, physical, virtual.
static const char* OrdinaryRangeName(Loader::SysvCall& call,const std::vector<Libs::LibKernel::Memory::FiberProtectedRange>& resources,bool (*read_byte)(uint64_t,char*),uint64_t child) {
 namespace M=Libs::LibKernel::Memory;
 if(const char* error=M::CheckFiberRanges(call.gp[0],call.gp[1],resources.data(),resources.size())) return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "CHILD_RANGE_REFUSED" : "INVENTORY_UNPROVEN";
 if(const char* error=M::SetVirtualRangeNameGuest(call.gp[0],call.gp[1],call.gp[2],read_byte,IsGuestCodeOrThunk,true)) return error;
 SetSysvResult(&call,int(0));
 return nullptr;
}
const char* RangeNameCall(const Import& import,Loader::SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 const bool clear=import.dbg_name=="Memory::KernelClearVirtualRangeName";
 const char* binding=clear ? "mkgXxsoxWHg[libkernel_v1][libkernel_v1.1][Func]" : "DGMG3JshrZU[libkernel_v1][libkernel_v1.1][Func]";
 if(import.name!=binding) return "BINDING_REFUSED";
 if(g->child) {
#if defined(KYTY_FEX_GUEST)
  if(g->call_depth!=1 || g->active_fiber_guest || Libs::Fiber::HasActiveContext() ||
     epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest || !EpochHeldBySelf()) return "CHILD_STATE_REFUSED";
#else
  return "CHILD_STATE_REFUSED";
#endif
 }
 bool active=false;
#if defined(KYTY_FEX_GUEST)
 if(Libs::Fiber::HasActiveContext() || g->active_fiber_guest) {
  if(!Libs::Fiber::fex_active_context || !g->active_fiber_guest || g->call_depth!=1 || epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest || !EpochHeldBySelf()) return "ACTIVE_FIBER_REFUSED";
  active=true;
 }
#else
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
#endif
 uint64_t stack=0,stack_size=0; const char* stack_why=nullptr;
 if(!PthreadGuestStack(&stack,&stack_size,&stack_why) || (!active && (rsp<stack || rsp-stack>=stack_size))) {
  Trace("STACK_REFUSED reason=%s rsp=%llx stack=%llx size=%llx",stack_why ? stack_why : "rsp_outside_stack",(unsigned long long)rsp,(unsigned long long)stack,(unsigned long long)stack_size);
  return "MAIN_STACK_UNPROVEN";
 }
#if defined(KYTY_FEX_GUEST)
 if(std::unique_lock registry(child_registry_mutex);g->child || live_children.load()>=2
#if defined(KYTY_FEX_GUEST)
 || !fibers_guest.empty() || g->active_fiber_guest
#endif
) {
#if defined(KYTY_FEX_GUEST)
  if(g->child && !ChildGuardCaller(stack,stack_size)) return "CHILD_STATE_REFUSED";
#endif
  M::FiberMemoryGuard memory;
  std::vector<M::FiberProtectedRange> resources;
#if defined(KYTY_FEX_GUEST)
  if(active && !fibers_guest.contains(g->active_fiber_guest)) return "FIBER_OWNER_REFUSED";
#endif
  if(const char* error=MultiAdmission(OpRangeName,call.gp[0],call.gp[1],&resources)) return error;
#if defined(KYTY_FEX_GUEST)
  if(active) {
   using Object=Libs::Fiber::GuestFiberObject;
   const uint64_t self=PthreadCurrentToken();
   const auto current=fibers_guest.find(g->active_fiber_guest);
   if(g!=principal_guest || self!=first_principal_token || stack!=principal_stack_guest || stack_size!=principal_stack_size || !Common::GuestMemory::Valid(stack,stack_size)) return "CHILD_STATE_REFUSED";
   if(current==fibers_guest.end() || current->second.owner!=self || current->second.runner!=self) return "FIBER_OWNER_REFUSED";
   const auto& f=current->second;
   if(const char* error=M::CheckFiberData(current->first,sizeof(Object),IsGuestCodeOrThunk,nullptr,0)) return error;
   const auto read=[](uint64_t address,void* value,uint64_t size) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(value),&got)==KERN_SUCCESS && got==size; };
   Object object {};
   if(!read(current->first,&object,sizeof(object)) || !f.generation || f.suspended || object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0 || object.state!=1 || object.addr_context!=f.stack || object.size_context!=f.size || object.entry!=f.entry || object.arg_on_initialize!=f.initial || (f.stack&15) || f.size<512 || (f.size&15) || f.size>64*1024*1024 || !Common::GuestMemory::Valid(f.stack,f.size) || object.context_start!=f.stack || object.context_end!=f.stack+f.size) return "FIBER_GENERATION_REFUSED";
   if(rsp<f.stack+8 || rsp-f.stack>f.size-8 || (rsp&7)) return "STACK_ARGUMENTS_REFUSED";
   if(const char* error=M::CheckFiberRanges(0,0,resources.data(),resources.size())) return error;
   auto frame_ranges=resources;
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
  auto read_byte=[](uint64_t address,char* out) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,1,false,&host) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==1; };
  uint32_t length=0; uint64_t fingerprint=0;
  const M::DirectGuardOwner clear_owner=clear && g->child && g->rendezvous_guest ?
      M::DirectGuardOwner{PthreadCurrentToken(),g->rendezvous_guest->incarnation} : M::DirectGuardOwner{};
  if(!clear && call.gp[1]!=0x4000) return OrdinaryRangeName(call,resources,read_byte,g->child ? PthreadCurrentToken() : 0);
  if(const char* error=M::SetVirtualRangeNameFex(call.gp[0],call.gp[1],clear ? 0 : call.gp[2],read_byte,IsGuestCodeOrThunk,resources.data(),resources.size(),&length,&fingerprint,clear,clear_owner)) return error;
  SetSysvResult(&call,int(0));
  uint64_t usable=0; const auto members=Members(&usable);
  return nullptr;
 }
#endif
 std::unique_lock registry(child_registry_mutex,std::try_to_lock);
 if(!registry.owns_lock()) return "CHILD_NOT_QUIESCENT";
 std::vector<M::FiberProtectedRange> resources; uint64_t token=0;
 if(const char* error=AdmitMprotectChild(&resources,&token)) return std::string_view(error)=="CHILD_NOT_QUIESCENT" ? "CHILD_NOT_QUIESCENT" : "CHILD_STATE_REFUSED";
 if(token==0) return "CHILD_STATE_REFUSED";
 resources.push_back({stack,stack_size,"main_stack"});
#if defined(KYTY_FEX_GUEST)
 if(g->errno_mapping) resources.push_back({g->errno_mapping,0x4000,"main_errno"});
 if(g->boot_env_mapping) resources.push_back({g->boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->localtime_mapping) resources.push_back({g->localtime_mapping,0x4000,"main_localtime"});
#endif
 if(CheckMprotectState(token)) return "CONTEXT_STATE_UNPROVEN";
 M::FiberMemoryGuard memory;
 auto read_byte=[](uint64_t address,char* out) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,1,false,&host) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==1; };
 uint32_t length=0; uint64_t fingerprint=0;
 if(!clear && call.gp[1]!=0x4000) return OrdinaryRangeName(call,resources,read_byte,token);
 if(const char* error=M::SetVirtualRangeNameFex(call.gp[0],call.gp[1],clear ? 0 : call.gp[2],read_byte,IsGuestCodeOrThunk,resources.data(),resources.size(),&length,&fingerprint,clear)) return error;
 SetSysvResult(&call,int(0));
 return nullptr;
}
#endif
