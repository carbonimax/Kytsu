// SPDX-License-Identifier: GPL-2.0-only
// Multi-child inventory and closed domain. One table of resources main-stack..creation-cell, built and read under E (held
// by the caller), then child_registry_mutex. Resource publication also takes the registry (including errno/localtime).
// Historical guest callers additionally hold G; the neutral CP reader retains current Direct aliases instead of G. What varies per operation
// is only its exemptions (exclusion matrix); there is no global exemption. The historical checks of each operation keep their
// codes and run first: the multi-child refusal only names a target that no historical check covers.
#if defined(KYTY_FEX_GUEST)
uint64_t Members(uint64_t* usable) {
 if(usable!=nullptr) *usable=usable_contexts.load();
 return live_children.load();
}
// FEX pointer of a member, through one accessor: a retired member is never read (the retired-member sanitizer counts violations).
FEXCore::Context::Context* MemberContext(const Child& child) {
#if defined(KYTY_FEX_TEST_HOOKS)
 if(child.retired_guest) ++retired_fex_reads;
#endif
 return child.retired_guest || !child.state ? nullptr : child.state->ctx.get();
}
const char* Inventory(std::vector<InventoryEntry>* inventory) {
 const uint64_t principal=first_principal_token;
 const auto unproven=[](const char* branch) { unproven_branch=branch; return "INVENTORY_UNPROVEN"; };
 if(principal_guest==nullptr || principal_stack_guest==0 || principal_stack_size==0) return unproven("principal");
 // Without the principal's token its own resources (main-stack, main-TLS, main-private, wait-cell) would be refused as another owner's.
 if(principal==0) return unproven("principal_token");
 auto add=[&](uint64_t address,uint64_t size,unsigned cls,uint64_t owner,uint64_t call,const char* resource) { if(size!=0) inventory->push_back({address,size,cls,owner,call,resource}); };
 const auto& principal_tcb=principal_guest->tcb_allocation;
 if(!principal_tcb.address || !Common::GuestMemory::Valid(principal_tcb.address,principal_tcb.size)) return unproven("principal_tcb");
 add(principal_stack_guest,principal_stack_size,1,principal,0,"main_stack");
 if(principal_guest->heap_trace_mapping) add(principal_guest->heap_trace_mapping,0x4000,3,principal,0,"main_heap_trace");
 for(const auto& r:principal_guest->tls_ranges) { if(r.size==0) return unproven("main_tls"); add(r.address,r.size,2,principal,0,"main_tls"); }
 add(principal_tcb.address,principal_tcb.size,2,principal,0,"main_tcb");
 // wait-cell of the principal: its blocking pthread cells and prefixes, published by WaitSection like a child's.
 for(unsigned i=0;i<4;++i) if(principal_guest->wait_handles[i]!=0) add(principal_guest->wait_handles[i],i<2 ? 8u : 256u,6,principal,0,"main_wait_handle");
 for(unsigned i=0;i<4;++i) if(principal_guest->suspended_wait_handles[i]!=0) add(principal_guest->suspended_wait_handles[i],i<2 ? 8u : 256u,6,principal,0,"main_suspended_wait_handle");
#if defined(KYTY_FEX_GUEST)
 if(principal_guest->errno_mapping!=0) add(principal_guest->errno_mapping,0x4000,3,principal,0,"main_errno");
 if(principal_guest->boot_env_mapping!=0) add(principal_guest->boot_env_mapping,0x4000,3,principal,0,"main_boot_env");
#endif
#if defined(KYTY_FEX_GUEST)
 if(principal_guest->localtime_mapping!=0) add(principal_guest->localtime_mapping,0x4000,3,principal,0,"main_localtime");
#endif
#if defined(KYTY_FEX_GUEST)
 if(principal_guest->agc_defaults_mapping!=0) add(principal_guest->agc_defaults_mapping,0x4000,3,principal,0,"main_agc_public_defaults");
 if(principal_guest->agc_internal_defaults_mapping!=0) add(principal_guest->agc_internal_defaults_mapping,0x4000,3,principal,0,"main_agc_internal_defaults");
#endif
 const auto member=[&](const Child& c,bool candidate) -> const char* {
  add(c.stack,c.stack_size,4,c.token,0,candidate ? "candidate_stack" : "stack");
  if(c.owns_stack) add(c.mapping,c.mapping_size,4,c.token,0,"stack_mapping");
  if(!c.state) return unproven("member_state");
  const auto& s=*c.state;
  if(!c.retired_guest) for(const auto& r:s.tls_ranges) { if(r.size==0) return unproven("member_tls"); add(r.address,r.size,5,c.token,0,"tls"); }
  const auto& tcb=s.tcb_allocation;
  if(tcb.size!=0) {
   if(!tcb.address || !Common::GuestMemory::Valid(tcb.address,tcb.size)) return unproven("member_tcb");
   add(tcb.address,tcb.size,5,c.token,0,"tcb");
  } else if(!c.retired_guest && (!c.exiting_guest || !tcb.address)) {
   return unproven(candidate ? "candidate_tcb" : "member_tcb");
  }
  // Normally a retired member only keeps its stack. A pinned allocation still has a live extent.
  if(c.retired_guest) return nullptr;
#if defined(KYTY_FEX_GUEST)
  if(s.errno_mapping!=0) add(s.errno_mapping,0x4000,5,c.token,0,"errno");
#endif
#if defined(KYTY_FEX_GUEST)
  if(s.localtime_mapping!=0) add(s.localtime_mapping,0x4000,5,c.token,0,"localtime");
#endif
  for(unsigned i=0;i<4;++i) if(s.wait_handles[i]!=0) add(s.wait_handles[i],i<2 ? 8u : 256u,6,c.token,0,"wait_handle");
  for(unsigned i=0;i<4;++i) if(s.suspended_wait_handles[i]!=0) add(s.suspended_wait_handles[i],i<2 ? 8u : 256u,6,c.token,0,"suspended_wait_handle");
  return nullptr;
 };
 for(const auto& [id,child]:children) if(const char* error=member(*child,false)) return error;
 if(pending_child) if(const char* error=member(*pending_child,true)) return error;
 for(const auto& r:retained_outputs_guest) add(r.address,r.size,7,r.tid,r.hle,"wait_output");
 for(const auto& r:create_cells_guest) add(r.address,r.size,8,r.tid,r.hle,r.resource);
#if defined(KYTY_FEX_GUEST)
 FiberInventory(inventory);
#endif
 return nullptr;
}
// The x86 path (lean bit 1), operations LeanInventoryOp does not skip: only the outputs other calls still hold, wait outputs
// and creation cells, are excluded (with their Direct aliases). The caller holds the registry.
void RetainedOutputs(std::vector<InventoryEntry>* inventory) {
 for(const auto& r:retained_outputs_guest) if(r.size!=0) inventory->push_back({r.address,r.size,7,r.tid,r.hle,"wait_output"});
 for(const auto& r:create_cells_guest) if(r.size!=0) inventory->push_back({r.address,r.size,8,r.tid,r.hle,r.resource});
}
// Exemptions of the matrix. Own stack: main-stack for the principal, child-stack of the caller's token for a child.
bool Exempt(unsigned op,const InventoryEntry& e,uint64_t self) {
 bool own_stack=(e.cls==1 || e.cls==4) && e.owner==self;
#if defined(KYTY_FEX_GUEST)
 if(e.cls==9 && std::string_view(e.resource)=="fiber_stack" && g->active_fiber_guest && fibers_guest.at(g->active_fiber_guest).generation==e.call && e.owner==self) own_stack=true;
#endif
 switch(op) {
  // A child caller's own stack (child-stack "stack", not its guard mapping) is exempt like the principal's main-stack.
  case OpCreateOutput: return (own_stack && std::string_view(e.resource)!="stack_mapping") || (e.cls==8 && e.owner==self && e.call==call_hle_guest && std::string_view(e.resource)=="create_output");
  case OpCreateStack: return e.cls==4 && pending_child && e.owner==pending_child->token && (std::string_view(e.resource)=="candidate_stack" || std::string_view(e.resource)=="stack_mapping");
  case OpGuard: case OpRangeName: return false;
  // A child caller's own child-stack "stack" too, only inside its usable span (own_interval below), never its guard mapping alone.
 case OpSemaOutput: return e.owner==self && (e.cls==1 || (e.cls==4 && std::string_view(e.resource)=="stack"));
  case OpWaitRead: case OpCancelOutput: case OpJoinOutput: case OpResetParamOutput: case OpQueryMemory: case OpContextCreate: case OpUserCreate: case OpPortCreate: case OpPortGetState: case OpSpeakerInfo: case OpPortSetAttributes: case OpQueueLevel: return own_stack;
  case OpUserPresets: case OpUserVibration: case OpPadInfo: case OpPadRead: case OpPadTriggerState: case OpImeKeyboardCallback: case OpConvertKeyboardType: case OpMouseRead: case OpSaveMemoryGet2: case OpUdsCreateEvent: case OpSaveTransferMount: case OpNpAccountId: case OpAgcPushMarker: case OpAgcResetQueue: case OpAgcCxIndirect: case OpAgcReleaseMem: case OpAgcPopMarker: case OpAgcWaitRegMem: case OpAgcNumInstances: case OpAgcShRange: case OpAgcPayloadAddress: case OpAgcDispatch: case OpAgcAcbEventWrite: case OpAgcContextStateOp: case OpAgcAcbAcquireMem: case OpAgcDcbEventWrite: case OpAgcCreatePrimState: case OpAgcDrawIndexAuto: case OpAgcCbNop: case OpAgcWriteData: case OpAgcWriteDataPatch: case OpAgcWaitPatchAddress: case OpAgcEopPatchAddress: case OpAgcDcbAcquireMem: case OpAgcSetIndexCount: case OpAgcUnknownKRz: case OpAgcSetIndexBuffer: case OpAgcAcbDmaData: case OpAgcSetBaseIndirectArgs: case OpAgcStallParser: case OpAgcDispatchIndirect: case OpAgcDcbDmaData: case OpAgcDrawIndexIndirect: case OpAgcWaitSafeRendering: case OpAgcGetLodStats: case OpAgcSetFlip: case OpSystemEvent: return own_stack;
  case OpEqueueWait: return own_stack || (e.cls==7 && e.owner==self && e.call==call_hle_guest);
  case OpWaitWrite: return own_stack || (e.cls==7 && e.owner==self && e.call==call_hle_guest);
  default: return false;
 }
}
thread_local bool alias_hit=false; // last InventoryOutput hit came from a physical Direct alias
thread_local bool inventory_trial=false; // hle_bridge_fast_on: a wider trial proof names no refusal cause
const char* InventoryCheck(unsigned op,uint64_t address,uint64_t size,const std::vector<Libs::LibKernel::Memory::FiberProtectedRange>& historical,const InventoryEntry** hit,const std::vector<InventoryEntry>& inventory);
bool SameInventory(const std::vector<InventoryEntry>& a,const std::vector<InventoryEntry>& b) {
 return a.size()==b.size() && std::equal(a.begin(),a.end(),b.begin(),[](const auto& x,const auto& y) { return x.address==y.address && x.size==y.size && x.cls==y.cls && x.owner==y.owner && x.call==y.call && x.resource==y.resource; });
}
const char* InventoryOutput(unsigned op,uint64_t address,uint64_t size,const std::vector<Libs::LibKernel::Memory::FiberProtectedRange>& historical,const InventoryEntry** hit) {
 // The lean HLE bridge: bit 2 inside a hold that took no R (any operation), bit 1 for the per-frame and wait operations (LeanInventoryOp).
 if(x86_hle_lean_hold || (LeanInventoryOp(op) && X86HleLean(1))) { *hit=nullptr; alias_hit=false; return nullptr; }
 static thread_local std::vector<InventoryEntry> inventory;
 inventory.clear(); *hit=nullptr;
 if(op>=OpSemaOutput && X86HleLean(1)) { RetainedOutputs(&inventory); return InventoryCheck(op,address,size,historical,hit,inventory); }
 // The AGC outputs (O32-O65) exempt only the caller's own stack interval, whatever the call (Exempt,
 // own_interval). Their pass depends on the inventory (compared entry by entry, this thread's token fixed), no active fiber
 // (cls 9 exemption), no historical ranges, and the guest ranges and host mappings of DirectAliasEntry (the stamp).
 const bool bridged=hle_bridge_fast_on && op>=OpAgcPushMarker && op<=OpAgcSetFlip && historical.empty() && g!=nullptr && !g->active_fiber_guest && size!=0;
 static thread_local std::vector<InventoryEntry> proven;
 static thread_local Libs::LibKernel::Memory::ProofWindows memo;
 if(const char* error=Inventory(&inventory)) { Trace("REFUSAL_CAUSE call=%llx:%llu branch=inventory_unproven_%s op=O%u target=%llx size=%llx",(unsigned long long)PthreadCurrentToken(),(unsigned long long)(g ? g->hle_calls : 0),unproven_branch,op,(unsigned long long)address,(unsigned long long)size); return error; }
 if(!bridged) return InventoryCheck(op,address,size,historical,hit,inventory);
 if(!SameInventory(inventory,proven)) { memo.Clear(); proven=inventory; }
 const auto now=Libs::LibKernel::Memory::ProofStamp::Now();
 if(memo.Hit(address,size,now)) {
  alias_hit=false;
  return nullptr;
 }
 uint64_t lo=0,hi=0;
 if(Libs::LibKernel::Memory::ProofWindows::Page(address,size,&lo,&hi)) {
  const InventoryEntry* wide=nullptr;
  inventory_trial=true;
  const char* error=InventoryCheck(op,lo,hi-lo,historical,&wide,inventory);
  inventory_trial=false;
  // The alias check passes a span with a hole vacuously (DirectAliasEntry): only an owned, fully mapped window
  // (the write proof) makes the pass hold for every target inside it.
  if(!error && Libs::LibKernel::Memory::CheckGuestWrite(lo,hi-lo)) { alias_hit=false; memo.Fill(lo,hi,now); return nullptr; }
 }
 const char* error=InventoryCheck(op,address,size,historical,hit,inventory);
 // Same rule for the exact target (the write proof also refuses address 0 and out-of-domain targets).
 if(!error && Libs::LibKernel::Memory::CheckGuestWrite(address,size)) memo.Fill(address,address+size,now);
 return error;
}
const char* InventoryCheck(unsigned op,uint64_t address,uint64_t size,const std::vector<Libs::LibKernel::Memory::FiberProtectedRange>& historical,const InventoryEntry** hit,const std::vector<InventoryEntry>& inventory) {
 // A target that a historical exclusion covers keeps the historical code: the caller's historical path refuses it.
 if(!historical.empty() && Libs::LibKernel::Memory::CheckFiberRanges(address,size,historical.data(),historical.size())!=nullptr) return nullptr;
 const uint64_t self=PthreadCurrentToken();
 bool own_interval=false;
 // OpSemaOutput counts only a child's child-stack: the principal's OpSemaOutput main-stack exemption stays unconditional, as before.
 if((op==OpCreateOutput || op==OpSemaOutput) && self!=0) for(const auto& e:inventory) {
  if(e.owner!=self || !((op==OpCreateOutput && e.cls==1 && std::string_view(e.resource)=="main_stack") || (e.cls==4 && std::string_view(e.resource)=="stack"))) continue;
  if(!Common::GuestMemory::Valid(e.address,e.size)) { unproven_branch="resource_bounds"; return "INVENTORY_UNPROVEN"; }
  if(address>=e.address && size<=e.size && address-e.address<=e.size-size) own_interval=true;
 }
 if(op==OpUserPresets || op==OpUserVibration || op==OpPadInfo || op==OpPadRead || op==OpPadTriggerState || op==OpImeKeyboardCallback || op==OpConvertKeyboardType || op==OpMouseRead || op==OpSaveMemoryGet2 || op==OpUdsCreateEvent || op==OpSaveTransferMount || op==OpNpAccountId || op==OpEqueueWait || op==OpAgcPushMarker || op==OpAgcResetQueue || op==OpAgcCxIndirect || op==OpAgcReleaseMem || op==OpAgcPopMarker || op==OpAgcWaitRegMem || op==OpAgcNumInstances || op==OpAgcShRange || op==OpAgcPayloadAddress || op==OpAgcDispatch || op==OpAgcAcbEventWrite || op==OpAgcContextStateOp || op==OpAgcAcbAcquireMem || op==OpAgcDcbEventWrite || op==OpAgcCreatePrimState || op==OpAgcDrawIndexAuto || op==OpAgcCbNop || op==OpAgcWriteData || op==OpAgcWriteDataPatch || op==OpAgcWaitPatchAddress || op==OpAgcEopPatchAddress || op==OpAgcDcbAcquireMem || op==OpAgcSetIndexCount || op==OpAgcUnknownKRz || op==OpAgcSetIndexBuffer || op==OpAgcAcbDmaData || op==OpAgcSetBaseIndirectArgs || op==OpAgcStallParser || op==OpAgcDispatchIndirect || op==OpAgcDcbDmaData || op==OpAgcDrawIndexIndirect || op==OpAgcWaitSafeRendering || op==OpAgcGetLodStats || op==OpAgcSetFlip || op==OpSystemEvent) for(const auto& e:inventory) {
  if(!Common::GuestMemory::Valid(e.address,e.size)) { unproven_branch="resource_bounds"; return "INVENTORY_UNPROVEN"; }
  if(e.owner==self && (std::string_view(e.resource)=="stack" || std::string_view(e.resource)=="main_stack" || (std::string_view(e.resource)=="fiber_stack" && Exempt(op,e,self))) && address>=e.address && size<=e.size && address-e.address<=e.size-size) own_interval=true;
 }
 alias_hit=false;
 static thread_local std::vector<Libs::LibKernel::Memory::FiberProtectedRange> others;
 static thread_local std::vector<const InventoryEntry*> owners;
 others.clear(); owners.clear();
 for(const auto& e:inventory) {
  // O19/O20/O21/O22/O23/O24/O25/O26/O27/O28/O29/O30/O31/O32/O33/O34/O35/O36/O37/O38/O39/O40/O41/O42/O43/O44/O45/O46/O47/O48/O49/O50/O51/O52/O53/O54/O55/O56/O57/O58/O59/O60/O61/O62/O63/O64/O65/O66 exempt the usable virtual stack interval only; another Direct view still meets its own stack entry.
  bool exempt=Exempt(op,e,self);
  // OpCreateOutput (and OpSemaOutput for a child's child-stack) may skip the enclosing mapping only inside the caller's whole usable virtual stack span.
  if((op==OpCreateOutput && (e.cls==1 || e.cls==4)) || (op==OpSemaOutput && e.cls==4)) exempt=own_interval && (exempt || (e.cls==4 && e.owner==self && std::string_view(e.resource)=="stack_mapping"));
#if defined(KYTY_FEX_GUEST)
  if(e.cls==9 && exempt) exempt=address>=e.address && size<=e.size && address-e.address<=e.size-size;
#endif
  if(exempt && ((op==OpEqueueWait && e.cls==7 && e.owner==self && e.call==call_hle_guest) || (op!=OpUserPresets && op!=OpUserVibration && op!=OpPadInfo && op!=OpPadRead && op!=OpPadTriggerState && op!=OpImeKeyboardCallback && op!=OpConvertKeyboardType && op!=OpMouseRead && op!=OpSaveMemoryGet2 && op!=OpUdsCreateEvent && op!=OpSaveTransferMount && op!=OpNpAccountId && op!=OpEqueueWait && op!=OpAgcPushMarker && op!=OpAgcResetQueue && op!=OpAgcCxIndirect && op!=OpAgcReleaseMem && op!=OpAgcPopMarker && op!=OpAgcWaitRegMem && op!=OpAgcNumInstances && op!=OpAgcShRange && op!=OpAgcPayloadAddress && op!=OpAgcDispatch && op!=OpAgcAcbEventWrite && op!=OpAgcContextStateOp && op!=OpAgcAcbAcquireMem && op!=OpAgcDcbEventWrite && op!=OpAgcCreatePrimState && op!=OpAgcDrawIndexAuto && op!=OpAgcCbNop && op!=OpAgcWriteData && op!=OpAgcWriteDataPatch && op!=OpAgcWaitPatchAddress && op!=OpAgcEopPatchAddress && op!=OpAgcDcbAcquireMem && op!=OpAgcSetIndexCount && op!=OpAgcUnknownKRz && op!=OpAgcSetIndexBuffer && op!=OpAgcAcbDmaData && op!=OpAgcSetBaseIndirectArgs && op!=OpAgcStallParser && op!=OpAgcDispatchIndirect && op!=OpAgcDcbDmaData && op!=OpAgcDrawIndexIndirect && op!=OpAgcWaitSafeRendering && op!=OpAgcGetLodStats && op!=OpAgcSetFlip && op!=OpSystemEvent) || own_interval)) continue;
  if(size!=0 && address<e.address+e.size && e.address<address+size) { *hit=&e; return "RESOURCE_OVERLAP_REFUSED"; }
  others.push_back({e.address,e.size,e.resource}); owners.push_back(&e);
 }
 // A Direct view of the target may alias a resource through another view of the same physical pages.
 const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,others.data(),others.size());
 if(alias==-2) { if(!inventory_trial) Trace("REFUSAL_CAUSE call=%llx:%llu branch=alias_unproven op=O%u target=%llx size=%llx",(unsigned long long)self,(unsigned long long)(g ? g->hle_calls : 0),op,(unsigned long long)address,(unsigned long long)size); return "INVENTORY_UNPROVEN"; }
 if(alias>=0) { alias_hit=true; *hit=owners[size_t(alias)]; return "RESOURCE_OVERLAP_REFUSED"; }
 return nullptr;
}
void InventoryRefusal(unsigned op,uint64_t address,uint64_t size,const InventoryEntry& hit) {
 Trace("REFUSAL_CAUSE call=%llx:%llu branch=resource_overlap op=O%u class=R%u owner=%llx owner_call=%llu resource=%s target=%llx size=%llx entry=%llx entry_size=%llx alias=%s",(unsigned long long)PthreadCurrentToken(),(unsigned long long)(g ? g->hle_calls : 0),op,hit.cls,(unsigned long long)hit.owner,(unsigned long long)hit.call,hit.resource,(unsigned long long)address,(unsigned long long)size,(unsigned long long)hit.address,(unsigned long long)hit.size,alias_hit ? "direct" : "virtual");
}
#if defined(KYTY_FEX_GUEST)
// A live semaphore can be shared from another thread's stack. Its mirror excludes every wait-output output under R and G.
const char* CheckRetainedWaitOutput(uint64_t address,uint64_t size) {
 std::vector<Libs::LibKernel::Memory::FiberProtectedRange> ranges;
 ranges.reserve(retained_outputs_guest.size());
 for(const auto& output:retained_outputs_guest) {
  if(address<output.address+output.size && output.address<address+size) return "WAIT_OUTPUT_OVERLAP_REFUSED";
  ranges.push_back({output.address,output.size,"wait_output"});
 }
 const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,ranges.data(),ranges.size());
 if(alias==-2) return "WAIT_OUTPUT_UNPROVEN";
 return alias>=0 ? "WAIT_OUTPUT_OVERLAP_REFUSED" : nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
const char* InventorySetFlip(uint64_t address,uint64_t size,uint64_t self,uint64_t active_fiber) {
 std::vector<InventoryEntry> inventory;
 if(const char* error=Inventory(&inventory)) return error;
 bool own_interval=false;
 const auto own_stack=[&](const InventoryEntry& e) {
  if(e.owner!=self || !e.resource) return false;
  if(active_fiber) {
   const auto it=fibers_guest.find(active_fiber);
   return it!=fibers_guest.end() && it->second.runner==self && e.cls==9 && std::string_view(e.resource)=="fiber_stack" && e.call==it->second.generation;
  }
  return (e.cls==1 && std::string_view(e.resource)=="main_stack") || (e.cls==4 && std::string_view(e.resource)=="stack");
 };
 for(const auto& e:inventory) {
  if(!e.resource || !Common::GuestMemory::Valid(e.address,e.size)) return "INVENTORY_UNPROVEN";
  if(own_stack(e) && size<=e.size && address>=e.address && address-e.address<=e.size-size) own_interval=true;
 }
 std::vector<Libs::LibKernel::Memory::FiberProtectedRange> others;
 std::vector<const InventoryEntry*> owners;
 for(const auto& e:inventory) {
  if(own_interval && (own_stack(e) || (!active_fiber && e.cls==4 && e.owner==self && std::string_view(e.resource)=="stack_mapping"))) continue;
  if(address<e.address+e.size && e.address<address+size) { alias_hit=false; InventoryRefusal(OpAgcSetFlip,address,size,e); return "RESOURCE_OVERLAP_REFUSED"; }
  others.push_back({e.address,e.size,e.resource});
  owners.push_back(&e);
 }
 const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,others.data(),others.size());
 if(alias>=0) { alias_hit=true; InventoryRefusal(OpAgcSetFlip,address,size,*owners[size_t(alias)]); return "RESOURCE_OVERLAP_REFUSED"; }
 return alias==-2 ? "INVENTORY_UNPROVEN" : nullptr;
}
#endif
void RetainOutput(uint64_t address,uint64_t hle,uint64_t size) { retained_outputs_guest.push_back({address,PthreadCurrentToken(),hle,size}); }
void RebindOutput(uint64_t old_hle,uint64_t new_hle) {
 std::lock_guard lock(child_registry_mutex);
 const auto self=PthreadCurrentToken();
 for(auto& r:retained_outputs_guest) if(r.tid==self && r.hle==old_hle) r.hle=new_hle;
}
void ReleaseOutput(uint64_t hle) {
 std::lock_guard lock(child_registry_mutex);
 const auto self=PthreadCurrentToken();
 std::erase_if(retained_outputs_guest,[&](const auto& r) { return r.tid==self && r.hle==hle; });
}
// Positive proof that the target touches no code. g->ranges holds every registered code range, live
// or retired, of every module (frozen while children live); FEX translates only inside them, so a
// range with translations is one of them and no counter is read.
bool ActiveCodeCore(uint64_t address,uint64_t size,const char** branch);
// hle_bridge_fast_on: "no code" over a window holds for any target inside it. Inputs: this engine's thunk page, done and
// trap addresses and its append-only code range list (identity tuple below), and the alias mappings (the stamp).
bool ActiveCodeGuest(uint64_t address,uint64_t size,const char** branch) {
 if(!hle_bridge_fast_on || g==nullptr) return ActiveCodeCore(address,size,branch);
 struct Identity { const void* g=nullptr; uint64_t thunk=0,done=0,trap=0; size_t ranges=0; bool operator==(const Identity&) const=default; };
 static thread_local Identity proven;
 static thread_local Libs::LibKernel::Memory::ProofWindows memo;
 const Identity now_identity{g,g->thunk_page,g->done,g->error_trap,g->ranges.size()};
 if(!(now_identity==proven)) { memo.Clear(); proven=now_identity; }
 const auto now=Libs::LibKernel::Memory::ProofStamp::Now();
 if(memo.Hit(address,size,now)) {
  return false;
 }
 uint64_t lo=0,hi=0;
 const char* wide=nullptr;
 if(Libs::LibKernel::Memory::ProofWindows::Page(address,size,&lo,&hi) && !ActiveCodeCore(lo,hi-lo,&wide)) { memo.Fill(lo,hi,now); return false; }
 const bool code=ActiveCodeCore(address,size,branch);
 // Address 0 and out-of-domain targets pass the alias query vacuously: never widen that pass to other targets.
 if(!code && address!=0 && Common::GuestMemory::Valid(address,size)) memo.Fill(address,address+size,now);
 return code;
}
bool ActiveCodeCore(uint64_t address,uint64_t size,const char** branch) {
 if(size==0 || size>UINT64_MAX-address) { *branch="bounds"; return true; }
 if(g->thunk_page!=0 && address<g->thunk_page+ThunkPageSize && g->thunk_page<address+size) { *branch="thunk_page"; return true; }
 // The engine's own return and trap addresses answer the executable-range query too (fexGuest.cpp QueryGuestExecutableRange).
 for(const uint64_t a:{g->done,g->error_trap}) if(a!=0 && a>=address && a-address<size) { *branch="thunk_page"; return true; }
 for(const auto& r:g->ranges) if(address<r.base+r.size && r.base<address+size) { *branch=r.translations!=0 ? "translated_code" : r.live ? "code_range" : "retired_code_range"; return true; }
 if(Libs::LibKernel::Memory::DirectAliasesCode(address,size,IsGuestCodeOrThunk)) { *branch="direct_code_alias"; return true; }
 return false;
}
// State fields of the published members, validated separately from their resources. A retired
// member is not refused (it occupies a place until join) but must be consistent; a usable one must be fully started.
#if defined(KYTY_FEX_GUEST)
bool FiberCreatePending() { return pending_child || !create_cells_guest.empty(); }
#endif
const char* MembersStable(const char** branch,uint64_t* token,bool allow_join_claimed) {
 if(live_children.load()!=children.size()+(pending_child ? 1 : 0)) { *branch="places"; *token=0; return "MEMBER_STATE_REFUSED"; }
 uint64_t usable=0; std::vector<uint64_t> identities;
 for(const auto& [id,c]:children) {
  *token=id;
  if(c->retired_guest) { if(!c->exiting_guest || c->usable_guest) { *branch="retired_state"; return "MEMBER_STATE_REFUSED"; } continue; }
  ++usable;
  if(!c->state) { *branch="state"; return "INVENTORY_UNPROVEN"; }
  bool ready=false,start=false; { std::lock_guard lock(c->mutex); ready=c->ready; start=c->start; }
  if(!c->initialized) { *branch="initialized"; return "MEMBER_STATE_REFUSED"; }
  // Join waits outside E while its live child still needs fiber transfers. Other operations keep the claim refusal.
  if(c->claimed && !allow_join_claimed) { *branch="claimed"; return "MEMBER_STATE_REFUSED"; }
  if(c->exiting_guest) { *branch="exiting"; return "MEMBER_STATE_REFUSED"; }
  if(!ready || !start || !c->usable_guest) { *branch="started"; return "MEMBER_STATE_REFUSED"; }
  const auto known=[&](uint64_t a) { for(const auto& r:c->state->tls_ranges) if(r.size!=0 && a>=r.address && a-r.address<r.size) return true; return false; };
  if(!known(c->fs_guest) || !known(c->gs_guest)) { *branch="fs_gs"; return "MEMBER_STATE_REFUSED"; }
  if(c->context_identity==0 || std::find(identities.begin(),identities.end(),c->context_identity)!=identities.end()) { *branch="identity"; return "MEMBER_STATE_REFUSED"; }
  identities.push_back(c->context_identity);
 }
 *token=0;
 if(usable!=usable_contexts.load()) { *branch="usable_count"; return "MEMBER_STATE_REFUSED"; }
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
bool ChildGuardCaller(uint64_t stack,uint64_t size) {
 const auto member=children.find(PthreadCurrentToken());
 if(member==children.end()) return false;
 const auto& child=*member->second;
 return child.state.get()==g && child.usable_guest && !child.retired_guest && stack==child.stack && size==child.stack_size;
}
#endif
void MemberRefusal(const char* branch,uint64_t token) {
 Trace("REFUSAL_CAUSE call=%llx:%llu branch=member_%s member=%llx places=%llu usable=%llu",(unsigned long long)PthreadCurrentToken(),(unsigned long long)(g ? g->hle_calls : 0),branch,(unsigned long long)token,(unsigned long long)live_children.load(),(unsigned long long)usable_contexts.load());
}
// Historical exclusions of a creation (single-child/stop classes): the principal side and the stack, TLS, errno and localtime of
// the first two members by token. wait-cell, wait-output, creation-cell, the members beyond them and a retired member's stack are multi-child
// exclusions with MULTI_CHILD_RESOURCE_OVERLAP_REFUSED.
// Child caller: the principal side is principal_guest's (TLS and stack main-stack in the side ranges),
// and the caller's own stack is left to the caller (pushed after the side ranges, like the principal's main_stack).
void HistoricalCreateRanges(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t attr_cell,bool with_candidate) {
 std::vector<uint64_t> tokens; for(const auto& [id,c]:children) tokens.push_back(id);
 std::sort(tokens.begin(),tokens.end());
 const uint64_t self=PthreadCurrentToken();
 const auto add=[&](const Child& c) {
  if(c.retired_guest) return;
  if(!g->child || c.token!=self) {
   ranges->push_back({c.stack,c.stack_size,"stack"});
   if(c.owns_stack) ranges->push_back({c.mapping,c.mapping_size,"stack"});
  }
  if(!c.state) return;
  const auto& s=*c.state;
  ranges->insert(ranges->end(),s.tls_ranges.begin(),s.tls_ranges.end());
#if defined(KYTY_FEX_GUEST)
  if(s.errno_mapping) ranges->push_back({s.errno_mapping,0x4000,"tls"});
#endif
#if defined(KYTY_FEX_GUEST)
  if(s.localtime_mapping) ranges->push_back({s.localtime_mapping,0x4000,"tls"});
#endif
 };
 for(size_t i=0;i<tokens.size() && i<2;++i) add(*children.at(tokens[i]));
 if(with_candidate && pending_child) add(*pending_child);
 // CreateMulti refuses a child caller without principal_guest before this point.
 const State& p=g->child ? *principal_guest : *g;
#if defined(KYTY_FEX_GUEST)
 if(p.errno_mapping) ranges->push_back({p.errno_mapping,0x4000,"main_errno"});
 if(p.boot_env_mapping) ranges->push_back({p.boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(p.localtime_mapping) ranges->push_back({p.localtime_mapping,0x4000,"main_localtime"});
#endif
 ranges->insert(ranges->end(),p.tls_ranges.begin(),p.tls_ranges.end());
 if(g->child) ranges->push_back({principal_stack_guest,principal_stack_size,"main_stack"});
 if(attr_cell!=0) ranges->push_back({attr_cell,8,"attr_cell"});
}
// Immutable engine tables of every usable member against the principal (thunk page, done, traps, ranges, imports).
// The reference is always the principal (a child caller is itself one of the members compared). Only fields frozen
// while children live are read from the principal's State, never its counters.
const char* MembersEngine(const State* reference) {
 const State* p=reference ? reference : g->child ? principal_guest : g;
 if(p==nullptr) return "JIT_STATE_UNPROVEN";
 for(const auto& [id,c]:children) {
  if(c->retired_guest) continue;
  const auto& state=*c->state;
  if(state.thunk_page!=p->thunk_page || state.done!=p->done || state.error_trap!=p->error_trap || state.ranges.size()!=p->ranges.size() || state.imports.size()!=p->imports.size()) return "JIT_STATE_UNPROVEN";
  for(size_t i=0;i<p->ranges.size();++i) { const auto& a=p->ranges[i]; const auto& b=state.ranges[i]; if(a.base!=b.base || a.size!=b.size || a.live!=b.live || a.module!=b.module) return "JIT_STATE_UNPROVEN"; }
  for(size_t i=0;i<p->imports.size();++i) { const auto& a=p->imports[i]; const auto& b=state.imports[i]; if(a.kind!=b.kind || a.signature!=b.signature || a.host_function!=b.host_function || a.adapter!=b.adapter || a.name!=b.name || a.dbg_name!=b.dbg_name) return "JIT_STATE_UNPROVEN"; }
 }
 return nullptr;
}
// x86_model bit 32, SetFlip site only: MembersEngine with the import comparison of a member memoized; the same
// verdict, the same authority. Imports change only by push_back with tables_dirty set (AddImportThunk, a module publication
// to a child), cleared by a seal that publishes them in a new view; a child copies them into a new State. A member compared
// equal under the same sealed views of itself and of the principal compares equal again. The scalars, sizes and ranges
// (range.live changes without tables_dirty) are compared every time.
const char* MembersEngineFlip(const State* reference) {
 namespace P=Libs::Graphics::PerfStats;
 using C=P::Counter;
 if((Common::GuestMemory::x86_model&32u)==0) return MembersEngine(reference);
 static std::atomic<bool> announced{false};
 if(!announced.exchange(true,std::memory_order_relaxed)) std::fprintf(stderr,"X86_MODEL bit=32 active check=%u\n",0u);
 const State* p=reference ? reference : g->child ? principal_guest : g;
 if(p==nullptr) return "JIT_STATE_UNPROVEN";
 struct Memo {
  const State* state=nullptr; const TableReadView* view=nullptr; uint64_t generation=0; const TableReadView* principal=nullptr; uint64_t principal_generation=0;
  bool operator==(const Memo&) const=default;
 };
 // Per calling thread: no lock, the key is read under the caller's authority like the tables themselves.
 thread_local std::vector<Memo> memos;
 if(memos.size()>256) memos.clear();
 enum : uint8_t { Hit, Cold, Changed, Dirty };
 static std::atomic<uint8_t> noted{0};
 const auto note=[](uint8_t cause,const char* name) { if((noted.fetch_or(uint8_t(1u<<cause),std::memory_order_relaxed)&(1u<<cause))==0) std::fprintf(stderr,"X86_FLIP_MEMO %s\n",name); };
 const auto* principal=p->tables_dirty ? nullptr : p->table_view.load(std::memory_order_acquire);
 const auto imports_equal=[&](const State& state) {
  for(size_t i=0;i<p->imports.size();++i) { const auto& a=p->imports[i]; const auto& b=state.imports[i]; if(a.kind!=b.kind || a.signature!=b.signature || a.host_function!=b.host_function || a.adapter!=b.adapter || a.name!=b.name || a.dbg_name!=b.dbg_name) return false; }
  return true;
 };
 for(const auto& [id,c]:children) {
  if(c->retired_guest) continue;
  const auto& state=*c->state;
  if(state.thunk_page!=p->thunk_page || state.done!=p->done || state.error_trap!=p->error_trap || state.ranges.size()!=p->ranges.size() || state.imports.size()!=p->imports.size()) return "JIT_STATE_UNPROVEN";
  for(size_t i=0;i<p->ranges.size();++i) { const auto& a=p->ranges[i]; const auto& b=state.ranges[i]; if(a.base!=b.base || a.size!=b.size || a.live!=b.live || a.module!=b.module) return "JIT_STATE_UNPROVEN"; }
  P::Add(C::X86FlipMembers,1);
  const auto* view=state.tables_dirty ? nullptr : state.table_view.load(std::memory_order_acquire);
  const Memo key{&state,view,view ? view->generation : 0,principal,principal ? principal->generation : 0};
  const auto memo=std::find_if(memos.begin(),memos.end(),[&](const Memo& m) { return m.state==&state; });
  const uint8_t cause=!view || !principal ? Dirty : memo==memos.end() ? Cold : !(*memo==key) ? Changed : Hit;
  if(cause==Hit) { P::Add(C::X86FlipHit,1); continue; }
  const auto start=std::chrono::steady_clock::now();
  const bool equal=imports_equal(state);
  const auto ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count());
  P::Add(C::X86FlipScanNs,ns);
  P::Add(cause==Cold ? C::X86FlipMissCold : cause==Changed ? C::X86FlipMissChanged : C::X86FlipMissDirty,1);
  note(cause,cause==Cold ? "miss=cold" : cause==Changed ? "miss=changed" : "miss=dirty");
  if(!equal) { if(memo!=memos.end()) memos.erase(memo); return "JIT_STATE_UNPROVEN"; }
  if(cause==Dirty) continue;
  if(memo==memos.end()) memos.push_back(key); else *memo=key;
 }
 return nullptr;
}
// Every refusal code of this mode that is an admission refusal before effect (class a): printed as a strict STOP.
bool AdmissionRefusal(const char* error) {
 if(error==nullptr) return false;
 const std::string_view e(error);
 return e=="CAPACITY_REFUSED" || e=="RESOURCE_OVERLAP_REFUSED" || e=="MEMBER_STATE_REFUSED" || e=="INVENTORY_UNPROVEN" || e=="ACTIVE_CODE_REFUSED" || e=="NESTED_EPOCH_REFUSED";
}
#endif
