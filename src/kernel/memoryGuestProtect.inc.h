// SPDX-License-Identifier: GPL-2.0-only
// Included in Memory; the caller retains child exclusion before taking this mutex.
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
struct FixtureAllocation { uint64_t address,size; std::vector<VirtualRanges::Range> mapping; };
static std::vector<FixtureAllocation> g_fixture_allocations;
bool FixturePrivateAllocation(uint64_t address,uint64_t size) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> ranges;
 if(address==0 || size==0 || address>=Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-address || !g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&ranges)) return false;
 for(const auto& r:ranges) if(!IsCommittedRangeType(r.type) || (r.protection & PROT_CPU_EXEC)!=0 || (r.type!=VirtualRangeType::Direct && r.type!=VirtualRangeType::Flexible && r.type!=VirtualRangeType::Stack)) return false;
 // Private fixture contract: allocation stays live and unpublished until the joined child and explicit clear.
 g_fixture_allocations.push_back({address,size,std::move(ranges)});
 return true;
}
void ClearFixturePrivateAllocations() { std::lock_guard<OperationMutex> lock(g_memory_operation_mutex); g_fixture_allocations.clear(); }
static bool FixtureProvenance(uint64_t address,uint64_t size,const std::vector<VirtualRanges::Range>& current) {
 for(const auto& allocation:g_fixture_allocations) {
  if(address<allocation.address || size>allocation.size || address-allocation.address>allocation.size-size) continue;
  bool matches=true;
  for(const auto& r:current) {
   const auto known=std::find_if(allocation.mapping.begin(),allocation.mapping.end(),[&](const auto& old) { return r.type==old.type && r.start>=old.start && r.size<=old.size && r.start-old.start<=old.size-r.size && (r.type!=VirtualRangeType::Direct || r.offset==old.offset+r.start-old.start); });
   if(known==allocation.mapping.end()) { matches=false; break; }
  }
  if(matches) return true;
 }
 return false;
}
#endif
#if defined(KYTY_FEX_GUEST)
const char* PrivateMemoryEffectGuest(uint64_t address,uint64_t size,const std::function<const char*()>& effect) {
 if(!size || !Common::GuestMemory::Valid(address,size)) return "PRIVATE_BOUNDS";
 return g_gpu_resources ? g_gpu_resources->PrivateMemoryEffectGuest(address,size,effect) : effect();
}
const char* CheckInitRanges(uint64_t address,uint64_t size,const FiberProtectedRange* ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 std::vector<FiberProtectedRange> protected_ranges;
 if(count) protected_ranges.assign(ranges,ranges+count);
 for(size_t i=0;i<count;++i) {
  const auto& p=ranges[i];
  if((std::string_view(p.resource)=="stack" || std::string_view(p.resource)=="main_stack") && p.address>=0x4000) {
   const uint64_t guard=(p.address & ~uint64_t(0x3fff))-0x4000;
   std::vector<VirtualRanges::Range> preceding;
   if(g_guest_address_space && g_virtual_ranges && g_guest_address_space->Owns(guard,0x4000) && g_virtual_ranges->QuerySpan(guard,0x4000,&preceding) && std::all_of(preceding.begin(),preceding.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && !(r.protection & 7); })) protected_ranges.push_back({guard,0x4000,"stack_guard"});
  }
 }
 return CheckFiberRanges(address,size,protected_ranges.data(),protected_ranges.size());
}
bool PrivateCpuSpan(uint64_t address,uint64_t size) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> ranges;
 if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->InventoryPrivate(address,size) || !g_virtual_ranges->QuerySpan(address,size,&ranges)) return false;
 return std::all_of(ranges.begin(),ranges.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && !(r.protection & PROT_CPU_EXEC); });
}
bool PrivateRuntimePage(uint64_t address) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> ranges;
 if((address & 0x3fff) || !g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->InventoryPrivate(address,0x4000) || !g_virtual_ranges->QuerySpan(address,0x4000,&ranges)) return false;
 return ranges.size()==1 && ranges[0].start==address && ranges[0].size==0x4000 && ranges[0].type==VirtualRangeType::Runtime && ranges[0].protection==3;
}
const char* MprotectElf(uint64_t address,uint64_t size,int prot,bool (*is_code)(uint64_t,uint64_t),int* result,const FiberProtectedRange* ranges,size_t count) {
 if(prot!=0x11 && prot!=0x12) return "ELF_RIGHTS";
 if(const auto error=CheckFiberRanges(address,size,ranges,count)) return error;
 return MprotectTransaction(address,size,prot,is_code,result,true,true);
}
#endif
const char* MprotectFex(uint64_t address,uint64_t size,int prot,bool (*is_code)(uint64_t,uint64_t),int* result,const FiberProtectedRange* protected_ranges,size_t count,bool child,bool inventoried,const char* (*invalidate)(uint64_t,uint64_t),FiberRangesCause* cause,DirectGuardOwner guard) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 DirectCpuMutation cpu_mutation;
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 *result=KERNEL_ERROR_EINVAL;
 if(address==0 || address>=Common::GuestMemory::Domain || (address & 0x3fff)!=0 || (size & 0x3fff)!=0 || size>Common::GuestMemory::Domain-address || (uint32_t(prot)&~0x37u)!=0) return nullptr;
 if(prot & (PROT_GPU_READ | PROT_GPU_WRITE)) return "GPU_FLAGS_REFUSED";
 if(size!=0 && (prot & PROT_CPU_EXEC)!=0) return "EXECUTABLE_TRANSITION_REFUSED";
 std::vector<FiberProtectedRange> resources(protected_ranges,protected_ranges+count);
 for(size_t i=0;i<count;++i) {
  const auto& p=protected_ranges[i];
  if(std::string_view(p.resource)!="stack" && std::string_view(p.resource)!="main_stack") continue;
  if(p.address>=0x4000) {
   const uint64_t guard=(p.address & ~uint64_t(0x3fff))-0x4000;
   std::vector<VirtualRanges::Range> preceding;
   if(g_virtual_ranges && g_guest_address_space && g_guest_address_space->Owns(guard,0x4000) && g_virtual_ranges->QuerySpan(guard,0x4000,&preceding) && std::all_of(preceding.begin(),preceding.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && (r.protection & 7)==0; })) resources.push_back({guard,0x4000,"stack_guard"});
  }
 }
 if(const char* error=CheckFiberRanges(address,size,resources.data(),resources.size(),cause)) return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "CHILD_RANGE_REFUSED" : "CHILD_STATE_REFUSED";
 bool mark_guard=false;
 if(child && size!=0) {
  std::vector<VirtualRanges::Range> target;
  *result=KERNEL_ERROR_ENOMEM;
  if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&target)) return nullptr;
  for(const auto& r:target) if(!IsCommittedRangeType(r.type)) return nullptr;
  bool proven=false;
#if defined(KYTY_FEX_GUEST)
  if(inventoried) {
   // 0xf3 as before; 0xf2 only on the exact view a successful RestoreDirectGuard left (its witness), so a guard
   // restored from 0xf3 can be guarded again, as on x86. A view created in 0xf2 never acquires guard provenance.
   mark_guard=guard && prot==0 && size==0x4000 && target.size()==1 && target[0].type==VirtualRangeType::Direct &&
              (target[0].protection==0xf3 || (target[0].protection==0xf2 && g_physical_memory->RestoredGuardView(address,size,target[0].offset))) &&
              target[0].memory_type==12 && g_physical_memory->OwnsDirectGuardBacking(target[0].offset,size);
   for(const auto& r:target) {
    if(r.type!=VirtualRangeType::Direct && r.type!=VirtualRangeType::Flexible) return "RESOURCE_TYPE_REFUSED";
    // Stored mapping rights are not the requested mprotect rights: CPU RW (0x03),
    // dormant GPU bits (0x30), and decoder-ignored compatibility bits (0xc0).
    // EXEC (0x04) and every other bit remain closed; GPU contexts and requested
    // GPU flags are rejected above independently, including with stored 0xf3.
    constexpr uint32_t stored_rights_mask=0x03u | 0x30u | 0xc0u;
    if((uint32_t(r.protection) & ~stored_rights_mask)!=0) return "RESOURCE_RIGHTS_REFUSED";
    if(is_code(r.start,r.size)) return "CODE_RANGE_REFUSED";
    if(!g_guest_address_space->InventoryMapping(r.start,r.size)) return "HOST_OWNERSHIP_UNPROVEN";
    if(r.type==VirtualRangeType::Direct) {
     uint64_t covered=0;
     for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) {
      if(alias.type!=VirtualRangeType::Direct) return "POOLED_REFUSED";
      if(alias.offset>UINT64_MAX-alias.size || r.offset>UINT64_MAX-r.size) return "ALIAS_STATE_UNPROVEN";
      const uint64_t begin=std::max(r.offset,alias.offset),end=std::min(r.offset+r.size,alias.offset+alias.size);
      if(begin>=end) continue;
      const uint64_t va=alias.start+begin-alias.offset;
      if(va!=r.start+begin-r.offset) return "PHYSICAL_ALIAS_REFUSED";
      if(alias.protection!=r.protection || alias.type!=VirtualRangeType::Direct) mark_guard=false;
      covered+=end-begin;
     }
     if(covered!=r.size) return "ALIAS_STATE_UNPROVEN";
    }
   }
   // Owned arena reservation without replacement plus exact mapping coverage excludes host malloc/mmap,
   // FEX caches/call-ret/altstacks/native stacks; Runtime type excludes guest TLS and HLE objects.
   proven=true;
  }
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
  if(!inventoried) proven=FixtureProvenance(address,size,target);
#endif
  if(!proven) return "SHARED_RANGE_UNPROVEN";
  if(inventoried && !invalidate) return "JIT_INVALIDATION_UNPROVEN";
  if(DirectPm4ProtectionBusy(address,size,prot)) { *result=KERNEL_ERROR_EBUSY; return nullptr; }
  if(!cpu_mutation.Begin(address,size,0,0,false)) { *result=KERNEL_ERROR_EBUSY; return nullptr; }
  if(inventoried) {
   if(const char* error=invalidate(address,size)) return error;
  }
 }
 const auto* error=MprotectTransaction(address,size,prot,is_code,result,true);
 if(!error && *result==OK && mark_guard) g_physical_memory->MarkGuard(address,size,guard);
 return error;
}
#endif
